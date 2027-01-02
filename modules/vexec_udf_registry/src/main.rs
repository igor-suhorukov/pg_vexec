// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
//! Stage one administrator-approved package or install verified Git DDL.
mod direct;
mod git;
mod native;
mod python;

use std::fs;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result, bail, ensure};
use clap::{Parser, Subcommand};
use reqwest::Url;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

#[derive(Parser)]
#[command(version, about = "Resolve and stage pg_vexec UDF packages")]
struct Options {
    #[command(subcommand)]
    action: Action,
    /// Interpreter matching the target server's plpython3u.
    #[arg(long, global = true, default_value = "python3")]
    python: String,
    /// Permit HTTP on the IPv4 loopback interface for local testing.
    #[arg(long, global = true)]
    loopback_http: bool,
}

#[derive(Subcommand)]
enum Action {
    /// Resolve a Git revision and emit the pinned manifest on stdout.
    Pin {
        #[arg(value_name = "MANIFEST_OR_GIT_LINK")]
        manifest: PathBuf,
        #[arg(long, alias = "expected_sha256")]
        expected_sha256: Option<String>,
    },
    /// Install Git DDL through psql using PGHOST, PGDATABASE and other libpq settings.
    Install {
        link: String,
        #[arg(long, alias = "target-schema")]
        schema: Option<String>,
        #[arg(long, alias = "expected_sha256")]
        expected_sha256: Option<String>,
    },
    /// Internal protocol for PostgreSQL's install_git.
    #[command(hide = true)]
    FetchDdl { link_hex: String },
    /// Resolve Python dependencies to hashed wheel requirements on stdout.
    Lock { manifest: PathBuf },
    /// Publish ROOT/NAME/VERSION atomically and print its absolute path.
    Stage {
        #[arg(value_name = "MANIFEST_OR_GIT_LINK")]
        manifest: PathBuf,
        #[arg(long, alias = "expected_sha256")]
        expected_sha256: Option<String>,
        #[arg(long)]
        root: PathBuf,
        /// Reviewed output from lock. Required for pip and Git dependencies.
        #[arg(long)]
        lock: Option<PathBuf>,
    },
}

#[derive(Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
struct Manifest {
    name: String,
    version: String,
    source: Source,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    functions: Vec<Function>,
}

#[derive(Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case", deny_unknown_fields)]
enum Source {
    Oci {
        reference: String,
        sha256: String,
    },
    NexusRaw {
        url: String,
        sha256: String,
    },
    Pip {
        #[serde(default = "pypi")]
        index: String,
    },
    Git(git::Source),
}

fn pypi() -> String {
    "https://pypi.org/simple/".into()
}

#[derive(Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
struct Function {
    name: String,
    arguments: Vec<String>,
    returns: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    entry: String,
    mode: Mode,
    #[serde(skip_serializing_if = "Option::is_none")]
    volatility: Option<Volatility>,
    #[serde(skip_serializing_if = "Option::is_none")]
    strict: Option<bool>,
    #[serde(skip_serializing_if = "Option::is_none")]
    parallel: Option<Parallel>,
}

impl Function {
    fn has_attributes(&self) -> bool {
        self.volatility.is_some() || self.strict.is_some() || self.parallel.is_some()
    }
}

#[derive(Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
enum Volatility {
    Immutable,
    Stable,
    Volatile,
}

#[derive(Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
enum Parallel {
    Safe,
    Restricted,
    Unsafe,
}

#[derive(Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "snake_case")]
enum Mode {
    Scalar,
    Vector,
    Batch,
}

fn url(value: &str, loopback_http: bool) -> Result<Url> {
    let url = Url::parse(value)?;
    ensure!(
        url.host_str().is_some()
            && url.username().is_empty()
            && url.password().is_none()
            && url.fragment().is_none()
            && url.query().is_none(),
        "use a repository URL without credentials, query or fragment"
    );
    ensure!(
        url.scheme() == "https"
            || (loopback_http && url.scheme() == "http" && url.host_str() == Some("127.0.0.1")),
        "registry requires HTTPS"
    );
    Ok(url)
}

fn identifier(value: &str) -> bool {
    value.starts_with(|c: char| c.is_ascii_alphabetic() || c == '_')
        && value.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
}

fn package_component(s: &str) -> bool {
    s.len() <= 128
        && s.starts_with(|c: char| c.is_ascii_alphanumeric())
        && s.chars()
            .all(|c| c.is_ascii_alphanumeric() || "._+-".contains(c))
}

impl Manifest {
    fn is_ddl(&self) -> bool {
        matches!(&self.source, Source::Git(source) if source.is_ddl())
    }

    fn read(path: &Path) -> Result<Self> {
        let spec: Self = serde_json::from_slice(&fs::read(path)?)?;
        for s in [&spec.name, &spec.version] {
            ensure!(package_component(s), "invalid package name or version");
        }
        ensure!(
            spec.is_ddl() || !spec.functions.is_empty(),
            "no functions declared"
        );
        if let Source::Git(source) = &spec.source {
            source.validate(&spec.functions)?;
        }
        for f in &spec.functions {
            ensure!(
                f.mode == Mode::Scalar || !f.has_attributes(),
                "volatility, strict and parallel require scalar mode"
            );
            ensure!(
                identifier(&f.name) && f.name.len() <= 63,
                "invalid SQL function name"
            );
            ensure!(
                (1..=100).contains(&f.arguments.len()),
                "expected 1 to 100 arguments"
            );
            if matches!(spec.source, Source::Pip { .. } | Source::Git(_)) {
                ensure!(
                    f.mode != Mode::Vector,
                    "Python and Git sources support scalar or batch mode"
                );
                if matches!(&spec.source, Source::Git(g) if !g.is_python()) {
                    continue;
                }
                ensure!(
                    f.entry
                        .split_once(':')
                        .is_some_and(|(m, s)| m.split('.').all(identifier) && identifier(s)),
                    "expected module:callable"
                );
            } else {
                ensure!(
                    f.mode != Mode::Batch,
                    "native code supports scalar or vector mode"
                );
                ensure!(identifier(&f.entry), "invalid C symbol");
            }
        }
        Ok(spec)
    }
}

fn sha256(bytes: &[u8]) -> String {
    hex::encode(Sha256::digest(bytes))
}

async fn execute(options: Options) -> Result<()> {
    let (mut spec, root, lock, resolved) = match &options.action {
        Action::Install {
            link,
            schema,
            expected_sha256,
        } => {
            let (spec, files) = direct::resolve(link, expected_sha256.as_deref(), &options).await?;
            return direct::install(&spec, files, schema.as_deref().unwrap_or(&spec.name));
        }
        Action::FetchDdl { link_hex } => {
            return direct::serve(link_hex, &options).await;
        }
        Action::Pin {
            manifest,
            expected_sha256,
        } => {
            let (mut spec, files) =
                direct::input(manifest, expected_sha256.as_deref(), &options).await?;
            if files.is_none() {
                let Source::Git(source) = &mut spec.source else {
                    bail!("pin requires a Git source");
                };
                source.fetch(&options, true).await?;
            }
            println!("{}", serde_json::to_string_pretty(&spec)?);
            return Ok(());
        }
        Action::Lock { manifest } => {
            let mut spec = Manifest::read(manifest)?;
            let (index, requirements) = match &mut spec.source {
                Source::Pip { index } => (
                    index.as_str(),
                    python::requirements(&spec.name, &spec.version)?,
                ),
                Source::Git(source) => {
                    let files = source.fetch(&options, false).await?;
                    (source.index.as_str(), files.requirements)
                }
                _ => bail!("lock requires a pip or Git source"),
            };
            return python::lock(index, &options, &requirements).await;
        }
        Action::Stage {
            manifest,
            expected_sha256,
            root,
            lock,
        } => {
            let (spec, files) =
                direct::input(manifest, expected_sha256.as_deref(), &options).await?;
            (spec, root, lock, files)
        }
    };
    fs::create_dir_all(root)?;
    let parent = root.canonicalize()?.join(&spec.name);
    fs::create_dir_all(&parent)?;
    ensure!(!parent.is_symlink(), "refusing symlinked package directory");
    let destination = parent.join(&spec.version);
    ensure!(
        !destination.try_exists()? && !destination.is_symlink(),
        "package version already exists: {}",
        destination.display()
    );

    let tmp = tempfile::Builder::new()
        .prefix(".stage-")
        .tempdir_in(&parent)?;
    let digest = match &mut spec.source {
        Source::Pip { index } => {
            let file = lock
                .as_ref()
                .context("pip requires --lock from the lock command")?;
            python::install(
                index,
                &options,
                file,
                tmp.path(),
                &python::requirements(&spec.name, &spec.version)?,
                None,
            )
            .await?
        }
        Source::Git(source) => {
            source
                .stage(&options, lock.as_deref(), tmp.path(), resolved)
                .await?
        }
        _ => {
            if lock.is_some() {
                bail!("--lock requires Python dependencies");
            }
            native::download(&spec.source, options.loopback_http, tmp.path()).await?
        }
    };
    // Older servers must never silently discard a declared function contract.
    let format = if spec.is_ddl() {
        3
    } else if spec.functions.iter().any(Function::has_attributes) {
        2
    } else {
        1
    };
    let receipt = serde_json::json!({"format": format, "package": spec, "sha256": digest});
    let bytes = serde_json::to_vec_pretty(&receipt)?;
    ensure!(bytes.len() <= 1024 * 1024, "receipt exceeds 1 MiB");
    fs::write(tmp.path().join("receipt.json"), bytes)?;
    // A competing successful publisher leaves a nonempty directory. rename
    // cannot overwrite it, and the losing TempDir cleans itself up.
    fs::rename(tmp.path(), &destination)?;
    println!("{}", destination.display());
    Ok(())
}

fn main() -> Result<()> {
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()?;
    runtime.block_on(Box::pin(execute(Options::parse())))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn repositories_keep_secrets_out_of_receipts() {
        for value in [
            "http://example.org",
            "https://user:secret@example.org/raw",
            "https://example.org/raw?token=secret",
            "file:///tmp/udf.so",
            "http://127.0.0.1.example.org",
        ] {
            assert!(url(value, true).is_err(), "{value}");
        }
        assert!(url("https://example.org/simple/", false).is_ok());
        assert!(url("http://127.0.0.1:8000", false).is_err());
        assert!(url("http://127.0.0.1:8000", true).is_ok());
    }

    #[test]
    fn git_ddl_supplies_its_own_signatures() {
        let tmp = tempfile::tempdir().unwrap();
        let path = tmp.path().join("manifest.json");
        let mut spec = serde_json::json!({
            "name":"demo", "version":"1", "source":{"type":"git","format":"ddl",
              "path":"demo.sql","repository":"https://git.example.org/demo","revision":"main"}
        });
        let read = |spec: &serde_json::Value| {
            fs::write(&path, spec.to_string()).unwrap();
            Manifest::read(&path)
        };
        assert!(read(&spec).unwrap().is_ddl());
        for (field, value) in [
            ("path", "demo.py"),
            ("format", "body"),
            ("format", "script"),
        ] {
            let mut bad = spec.clone();
            bad["source"][field] = value.into();
            assert!(read(&bad).is_err());
        }
        spec["functions"] = serde_json::json!([{"name":"f", "mode":"scalar", "arguments":["int4"], "returns":"int4"}]);
        assert!(read(&spec).is_err());
    }

    #[test]
    fn rejects_invalid_manifests_before_staging() {
        let tmp = tempfile::tempdir().unwrap();
        let path = tmp.path().join("manifest.json");
        let mut spec = serde_json::json!({
            "name": "demo", "version": "1.0", "source": {"type": "pip"},
            "functions": [{"name":"plus", "arguments":["int4"], "returns":"int4",
                "entry":"project.udf:plus", "mode":"batch"}]
        });
        let read = |input: &serde_json::Value| {
            fs::write(&path, input.to_string()).unwrap();
            Manifest::read(&path)
        };
        assert!(read(&spec).is_ok());
        let mut scalar = spec.clone();
        let func = &mut scalar["functions"][0];
        func["mode"] = "scalar".into();
        func["volatility"] = "volatile".into();
        func["strict"] = false.into();
        func["parallel"] = "unsafe".into();
        assert!(read(&scalar).is_ok());
        for (field, value) in [
            ("mode", "batch"),
            ("volatility", "unknown"),
            ("parallel", "safe; SELECT 1"),
            ("strict", "false"),
        ] {
            let mut bad = scalar.clone();
            bad["functions"][0][field] = value.into();
            assert!(read(&bad).is_err(), "{field}");
        }
        for field in ["version", "name"] {
            let mut bad = spec.clone();
            bad[field] = "../demo".into();
            assert!(read(&bad).is_err());
        }
        for entry in ["project", "project:func()", "a..b:foo", "a:x:y"] {
            spec["functions"][0]["entry"] = entry.into();
            assert!(read(&spec).is_err());
        }
        spec["functions"][0]["entry"] = "demo:plus".into();
        spec["functions"][0]["mode"] = "vector".into();
        assert!(read(&spec).is_err());
    }
}
