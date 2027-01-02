// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
//! Read exact blobs from a commit. No checkout, hooks, filters or submodules.
use std::env;
use std::fs;
use std::num::NonZeroU32;
use std::path::Path;
use std::sync::atomic::AtomicBool;
use std::time::Duration;

use anyhow::{Context, Result, bail, ensure};
use base64::{Engine, engine::general_purpose::STANDARD};
use gix::protocol::transport::client::blocking_io::http;
use serde::{Deserialize, Serialize};
use uv_pep508::{Requirement, VersionOrUrl};

use crate::{Function, Options, identifier, pypi, python, sha256, url};

#[derive(Clone, Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "lowercase")]
enum Format {
    Body,
    Ddl,
}

#[derive(Clone, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Source {
    repository: String,
    revision: String,
    path: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    format: Option<Format>,
    #[serde(skip_serializing_if = "Option::is_none")]
    commit: Option<String>,
    #[serde(alias = "expected_sha256", skip_serializing_if = "Option::is_none")]
    sha256: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    requirements: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    requirements_sha256: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    lock_sha256: Option<String>,
    #[serde(default = "pypi")]
    pub index: String,
}

pub struct Files {
    pub body: Vec<u8>,
    pub requirements: Vec<Requirement>,
    pub version: String,
}

fn full_id(id: &str) -> bool {
    matches!(id.len(), 40 | 64) && id.bytes().all(|b| b.is_ascii_hexdigit())
}

fn validate_path(path: &str) -> Result<()> {
    ensure!(
        !path.contains(['\\', '\0'])
            && path
                .split('/')
                .all(|part| !matches!(part, "" | "." | ".." | ".git")),
        "expected a relative path to a regular Git file"
    );
    Ok(())
}

fn headers() -> Result<Vec<String>> {
    let auth = match (
        env::var("VEXEC_GIT_USER").ok(),
        env::var("VEXEC_GIT_PASSWORD").ok(),
        env::var("VEXEC_GIT_TOKEN").ok(),
    ) {
        (None, None, None) => return Ok(vec![]),
        (Some(user), Some(password), None) => {
            format!("Basic {}", STANDARD.encode(format!("{user}:{password}")))
        }
        (None, None, Some(token))
            if !token.is_empty() && token.bytes().all(|b| b.is_ascii_graphic()) =>
        {
            format!("Bearer {token}")
        }
        _ => bail!("use VEXEC_GIT_USER and VEXEC_GIT_PASSWORD or VEXEC_GIT_TOKEN"),
    };
    Ok(vec![format!("Authorization: {auth}")])
}

fn read_blob(tree: &gix::Tree<'_>, path: &str) -> Result<Vec<u8>> {
    let entry = tree
        .lookup_entry_by_path(path)?
        .with_context(|| format!("missing Git file {path}"))?;
    ensure!(entry.mode().is_blob(), "expected a regular file at {path}");
    ensure!(
        (1..=8 * 1024 * 1024).contains(&entry.id().header()?.size()),
        "invalid file size at {path}"
    );
    let blob = entry.object()?.try_into_blob()?;
    ensure!(
        std::str::from_utf8(&blob.data).is_ok() && !blob.data.contains(&0),
        "expected UTF-8 text at {path}"
    );
    Ok(blob.data.clone())
}

fn dependencies(path: &str, data: &[u8]) -> Result<Vec<Requirement>> {
    let text = std::str::from_utf8(data)?;
    let lines: Vec<String> = if Path::new(path).ends_with("pyproject.toml") {
        let project: toml::Value = toml::from_str(text)?;
        project
            .get("project")
            .and_then(|p| p.get("dependencies"))
            .context("expected static project.dependencies")?
            .clone()
            .try_into()?
    } else {
        text.lines()
            .map(|line| line.split('#').next().unwrap().trim())
            .filter(|line| !line.is_empty())
            .map(str::to_owned)
            .collect()
    };
    ensure!(!lines.is_empty(), "empty Git requirements");
    lines
        .into_iter()
        .map(|line| {
            ensure!(
                !line.contains(['\n', '\r']),
                "expected one requirement per line"
            );
            let req: Requirement = line
                .parse()
                .context("expected a Python index requirement")?;
            ensure!(
                !matches!(req.version_or_url, Some(VersionOrUrl::Url(_))),
                "direct URLs are not allowed in Git dependencies"
            );
            Ok(req)
        })
        .collect()
}

impl Source {
    pub fn direct(link: &str, expected: Option<&str>, loopback: bool) -> Result<(String, Self)> {
        use percent_encoding::percent_decode_str;

        let (remote, file) = link
            .strip_prefix("git+")
            .and_then(|s| s.split_once('#'))
            .context("expected git+https://HOST/REPO@REVISION#PATH")?;
        let (repository, revision) = remote.rsplit_once('@').context("missing Git revision")?;
        ensure!(
            !repository.contains('@') && !file.contains('#'),
            "invalid Git link"
        );
        let remote = url(repository, loopback)?;
        ensure!(remote.path() != "/", "missing Git repository path");
        let path = percent_decode_str(file).decode_utf8()?.into_owned();
        let revision = percent_decode_str(revision).decode_utf8()?.into_owned();
        ensure!(
            !revision.chars().any(char::is_control),
            "invalid Git revision"
        );
        ensure!(
            path.ends_with(".sql") || path.ends_with(".plpgsql"),
            "direct Git links require SQL or PL/pgSQL DDL"
        );
        let name = Path::new(&path)
            .file_stem()
            .and_then(|s| s.to_str())
            .context("missing file name")?
            .to_owned();
        ensure!(
            crate::package_component(&name),
            "invalid package name from Git file stem"
        );
        if let Some(hash) = expected {
            ensure!(
                hash.len() == 64 && hash.bytes().all(|b| b.is_ascii_hexdigit()),
                "expected_sha256 must contain 64 hex digits"
            );
        }
        let source = Self {
            repository: repository.to_owned(),
            revision,
            path,
            format: Some(Format::Ddl),
            commit: None,
            sha256: expected.map(str::to_ascii_lowercase),
            requirements: None,
            requirements_sha256: None,
            lock_sha256: None,
            index: pypi(),
        };
        source.validate(&[])?;
        Ok((name, source))
    }

    pub fn is_ddl(&self) -> bool {
        self.format == Some(Format::Ddl)
    }

    pub fn is_python(&self) -> bool {
        self.path.ends_with(".py")
    }

    fn module(&self) -> &str {
        self.path
            .rsplit('/')
            .next()
            .unwrap()
            .strip_suffix(".py")
            .expect("validated Python source")
    }

    pub fn validate(&self, functions: &[Function]) -> Result<()> {
        validate_path(&self.path)?;
        if self.is_python() {
            ensure!(self.format.is_none(), "format is only for SQL or PL/pgSQL");
            ensure!(
                identifier(self.module())
                    && functions.iter().all(|f| f
                        .entry
                        .split_once(':')
                        .is_some_and(|(name, _)| name == self.module())),
                "Python entries must match the Git module filename"
            );
        } else {
            ensure!(
                self.path.ends_with(".sql") || self.path.ends_with(".plpgsql"),
                "expected a .py, .sql or .plpgsql file"
            );
            if self.is_ddl() {
                ensure!(
                    functions.is_empty(),
                    "DDL scripts declare their own functions. Omit functions from the manifest"
                );
            } else {
                ensure!(
                    functions.len() == 1 && functions[0].entry.is_empty(),
                    "a SQL or PL/pgSQL body declares one function without entry"
                );
            }
        }
        if let Some(path) = &self.requirements {
            ensure!(
                self.is_python(),
                "only Python functions can declare dependencies"
            );
            validate_path(path)?;
        } else {
            ensure!(
                self.requirements_sha256.is_none() && self.lock_sha256.is_none(),
                "unexpected dependency hash without requirements"
            );
        }
        ensure!(!self.revision.is_empty(), "missing Git revision");
        if let Some(id) = &self.commit {
            ensure!(
                full_id(id) && (!full_id(&self.revision) || self.revision.eq_ignore_ascii_case(id)),
                "invalid or inconsistent Git commit pin"
            );
        }
        Ok(())
    }

    fn clone_revision(&self, destination: &Path, loopback: bool) -> Result<gix::Repository> {
        let remote = url(&self.repository, loopback)?;
        let auth = headers()?;
        let mut fetch = gix::clone::PrepareFetch::new(
            remote.as_str(),
            destination,
            gix::create::Kind::Bare,
            Default::default(),
            gix::open::Options::isolated(),
        )?
        .with_shallow(gix::remote::fetch::Shallow::DepthAtRemote(NonZeroU32::MIN))
        .configure_connection(move |connection| {
            connection.set_credentials(|_| Ok(None));
            connection.set_transport_options(Box::new(http::Options {
                extra_headers: auth.clone(),
                follow_redirects: http::options::FollowRedirects::None,
                connect_timeout: Some(Duration::from_secs(30)),
                ..Default::default()
            }));
            Ok(())
        });
        let revision = self.commit.as_ref().unwrap_or(&self.revision);
        fetch = if full_id(revision) || revision.starts_with("refs/") || revision == "HEAD" {
            fetch.with_revision(Some(revision.as_str()))?
        } else {
            fetch.with_ref_name(Some(revision.as_str()))?
        };
        let (repo, _) = fetch
            .fetch_only(gix::progress::Discard, &AtomicBool::new(false))
            .context("Git fetch failed")?;
        Ok(repo)
    }

    fn snapshot(mut self, loopback: bool) -> Result<(Self, Files)> {
        let tmp = tempfile::tempdir()?;
        let repo = self.clone_revision(tmp.path(), loopback)?;
        let commit = repo.head_commit()?;
        let id = commit.id.to_string();
        let requested = self.commit.as_ref().unwrap_or(&self.revision);
        ensure!(
            !full_id(requested) || id.eq_ignore_ascii_case(requested),
            "Git commit mismatch"
        );
        // gix leaves short branch names attached and detaches HEAD for tags.
        // Full refs, explicit commits and HEAD use with_revision, always detached.
        let tag = self.revision.strip_prefix("refs/tags/").or_else(|| {
            (!self.revision.starts_with("refs/")
                && self.revision != "HEAD"
                && !full_id(&self.revision)
                && self.commit.is_none()
                && repo.head_name().is_ok_and(|v| v.is_none()))
            .then_some(self.revision.as_str())
        });
        let version = tag
            .filter(|s| crate::package_component(s))
            .unwrap_or(&id)
            .to_owned();
        self.commit = Some(id);
        let tree = commit.tree()?;
        let body = read_blob(&tree, &self.path)?;
        let digest = sha256(&body);
        ensure!(
            self.sha256.as_ref().is_none_or(|pin| pin == &digest),
            "Git source SHA-256 mismatch"
        );
        self.sha256 = Some(digest);
        let requirements = if let Some(path) = &self.requirements {
            let data = read_blob(&tree, path)?;
            let hash = sha256(&data);
            ensure!(
                self.requirements_sha256
                    .as_ref()
                    .is_none_or(|pin| pin == &hash),
                "Git requirements SHA-256 mismatch"
            );
            self.requirements_sha256 = Some(hash);
            dependencies(path, &data)?
        } else {
            Vec::new()
        };
        Ok((
            self,
            Files {
                body,
                requirements,
                version,
            },
        ))
    }

    pub async fn fetch(&mut self, options: &Options, pin: bool) -> Result<Files> {
        if !pin {
            ensure!(
                (self.commit.is_some() || full_id(&self.revision))
                    && self.sha256.is_some()
                    && (self.requirements.is_none() || self.requirements_sha256.is_some()),
                "Git requires a full commit and file hashes. Run pin first"
            );
        }
        url(&self.index, options.loopback_http)?;
        let source = self.clone();
        let loopback = options.loopback_http;
        let (resolved, files) =
            tokio::task::spawn_blocking(move || source.snapshot(loopback)).await??;
        *self = resolved;
        Ok(files)
    }

    pub async fn stage(
        &mut self,
        options: &Options,
        lock: Option<&Path>,
        dir: &Path,
        resolved: Option<Files>,
    ) -> Result<String> {
        let files = match resolved {
            Some(files) => files,
            None => self.fetch(options, false).await?,
        };
        self.lock_sha256 = match (files.requirements.is_empty(), lock) {
            (false, Some(path)) => Some(
                python::install(
                    &self.index,
                    options,
                    path,
                    dir,
                    &files.requirements,
                    self.lock_sha256.as_deref(),
                )
                .await?,
            ),
            (false, None) => bail!("Git dependencies require --lock from the lock command"),
            (true, Some(_)) => bail!("Git source has no dependencies"),
            (true, None) => None,
        };
        let file = if self.is_python() {
            let site = dir.join("site");
            fs::create_dir_all(&site)?;
            site.join(format!("{}.py", self.module()))
        } else if self.is_ddl() {
            dir.join("functions.sql")
        } else {
            dir.join("body.sql")
        };
        use std::io::Write;
        fs::File::create_new(file)?.write_all(&files.body)?;
        self.sha256.clone().context("missing verified file digest")
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn repository_files_are_relative() {
        for path in [
            "",
            "a/",
            "../a",
            "a/../b",
            "a/./b",
            "a//b",
            "/a",
            ".git/config",
            "a\\b",
        ] {
            assert!(validate_path(path).is_err(), "{path}");
        }
        assert!(validate_path("udfs/score.py").is_ok());
    }

    #[test]
    fn requirements_are_index_packages_only() {
        for line in [
            "-r other.txt",
            "--extra-index-url https://other",
            "demo @ https://other/demo.whl",
            "./build",
        ] {
            assert!(
                dependencies("requirements.txt", line.as_bytes()).is_err(),
                "{line}"
            );
        }
        let requirements = dependencies(
            "requirements.txt",
            b"# dependencies\ndemo>=1 # pinned by lock\n",
        )
        .unwrap();
        assert_eq!(requirements[0].name.as_str(), "demo");
        let project = dependencies(
            "src/pyproject.toml",
            b"[project]\ndependencies=['demo>=1', 'helper']\n",
        )
        .unwrap();
        assert_eq!(project.len(), 2);
        assert!(dependencies("pyproject.toml", b"[project]\ndynamic=['dependencies']").is_err());
    }

    #[test]
    fn accepts_only_full_commit_pins() {
        assert!(!full_id("123abcd"));
        assert!(!full_id(&"z".repeat(40)));
        assert!(full_id(&"f".repeat(40)));
        assert!(full_id(&"0".repeat(64)));
    }
}
