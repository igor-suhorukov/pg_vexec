// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
//! A manifest-free DDL reference uses exactly one verified snapshot.
use std::io::Write;
use std::path::Path;
use std::process::{Command, Stdio};

use anyhow::{Context, Result, ensure};
use base64::{Engine, engine::general_purpose::STANDARD};

use crate::{Manifest, Options, Source, git};

pub async fn resolve(
    link: &str,
    expected: Option<&str>,
    options: &Options,
) -> Result<(Manifest, git::Files)> {
    let (name, mut source) = git::Source::direct(link, expected, options.loopback_http)?;
    let files = source.fetch(options, true).await?;
    let spec = Manifest {
        name,
        version: files.version.clone(),
        source: Source::Git(source),
        functions: Vec::new(),
    };
    Ok((spec, files))
}

pub async fn input(
    path: &Path,
    expected: Option<&str>,
    options: &Options,
) -> Result<(Manifest, Option<git::Files>)> {
    if let Some(link) = path.to_str().filter(|s| s.starts_with("git+")) {
        let (spec, files) = resolve(link, expected, options).await?;
        return Ok((spec, Some(files)));
    }
    ensure!(
        expected.is_none(),
        "for a manifest, use source.sha256 or source.expected_sha256"
    );
    Ok((Manifest::read(path)?, None))
}

// One COPY-safe line. No file content or SQL identifiers are interpolated into SQL.
fn payload(spec: &Manifest, files: git::Files) -> Result<String> {
    let record = serde_json::json!({"package": spec, "script": std::str::from_utf8(&files.body)?});
    Ok(STANDARD.encode(serde_json::to_vec(&record)?))
}

pub async fn serve(link_hex: &str, options: &Options) -> Result<()> {
    let link = String::from_utf8(hex::decode(link_hex)?)?;
    let (spec, files) = resolve(&link, None, options).await?;
    println!("{}", payload(&spec, files)?);
    Ok(())
}

pub fn install(spec: &Manifest, files: git::Files, schema: &str) -> Result<()> {
    let data = payload(spec, files)?;
    let mut child = Command::new("psql")
        .args(["-X", "-qAt", "--set=ON_ERROR_STOP=1"])
        .arg(format!("--set=registry_schema={schema}"))
        .env_remove("VEXEC_GIT_USER")
        .env_remove("VEXEC_GIT_PASSWORD")
        .env_remove("VEXEC_GIT_TOKEN")
        .stdin(Stdio::piped())
        .spawn()
        .context("cannot run psql. Use stage for offline installation")?;
    let mut pipe = child.stdin.take().context("missing psql input")?;
    let sent = writeln!(
        pipe,
        r"BEGIN;
CREATE TEMP TABLE registry_input(payload text) ON COMMIT DROP;
COPY pg_temp.registry_input FROM STDIN;
{data}
\.
SELECT vexec_udf_registry.install_git_data(payload, :'registry_schema', NULL)
FROM pg_temp.registry_input;
COMMIT;"
    );
    drop(pipe);
    ensure!(child.wait()?.success(), "PostgreSQL installation failed");
    sent?;
    eprintln!(
        "Installed {} {} in schema {}",
        spec.name, spec.version, schema
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn requires_a_safe_git_ddl_reference() {
        let parse = |link| git::Source::direct(link, None, false);
        for bad in [
            "https://git.example/team.git@v1#f.sql",
            "git+https://git.example/team.git#f.sql",
            "git+https://git.example/team.git@#f.sql",
            "git+https://user:pw@git.example/team.git@v1#f.sql",
            "git+https://git.example/team.git@v1#%2e%2e/f.sql",
            "git+https://git.example/team.git@v1#f.py",
            "git+file:///repo@main#f.sql",
            "git+http://git.example/repo@main#f.sql",
        ] {
            assert!(parse(bad).is_err(), "{bad}");
        }
        let good = "git+https://git.example/team.git@refs/heads/main#my%20folder/risk.plpgsql";
        let (name, src) = parse(good).unwrap();
        assert_eq!(name, "risk");
        let json = serde_json::to_value(src).unwrap();
        assert_eq!(json["path"], "my folder/risk.plpgsql");
        assert_eq!(json["revision"], "refs/heads/main");
        assert!(git::Source::direct(good, Some("nope"), false).is_err());
    }
}
