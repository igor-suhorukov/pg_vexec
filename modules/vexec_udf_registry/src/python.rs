// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
//! Use uv's command layer in-process. Each invocation owns its runtime and
//! initializes uv once, including its process-global caches and logging.
use std::collections::HashMap;
use std::fs;
use std::path::Path;

use anyhow::{Context, Result, ensure};
use clap::Parser;
use uv_command_support::ExitStatus;
use uv_normalize::PackageName;
use uv_pep440::Version;
use uv_pep508::{Requirement, VersionOrUrl};

use crate::{Options, sha256, url};

pub fn requirements(name: &str, version: &str) -> Result<Vec<Requirement>> {
    let name: PackageName = name.parse()?;
    let version: Version = version.parse()?;
    Ok(vec![format!("{name}=={version}").parse()?])
}

async fn run(index: &str, options: &Options, action: &str, extra: &[&str]) -> Result<()> {
    // --no-config disables file discovery. uv still reads environment
    // variables, including additional sources with higher priority.
    for key in [
        "UV_INDEX",
        "UV_EXTRA_INDEX_URL",
        "UV_INDEX_URL",
        "UV_FIND_LINKS",
        "UV_CONSTRAINT",
        "UV_OVERRIDE",
        "UV_INSECURE_HOST",
        "UV_CONFIG_FILE",
    ] {
        ensure!(
            std::env::var_os(key).is_none(),
            "unset {key} when using a registry manifest"
        );
    }
    let index = format!("vexec={}", url(index, options.loopback_http)?);
    let args = [
        "uv",
        "--no-config",
        "--no-python-downloads",
        "--no-progress",
        "pip",
        action,
        "--default-index",
        &index,
        "--only-binary",
        ":all:",
        "--python",
        &options.python,
    ];
    let cli = uv_cli::Cli::try_parse_from(args.into_iter().chain(extra.iter().copied()))?;
    let status = Box::pin(uv::run(cli, uv::GlobalInitialization::Initialize)).await?;
    ensure!(
        matches!(status, ExitStatus::Success),
        "uv pip {action} failed"
    );
    Ok(())
}

fn path(path: &Path) -> Result<&str> {
    path.to_str().context("expected a UTF-8 staging path")
}

pub async fn lock(index: &str, options: &Options, roots: &[Requirement]) -> Result<()> {
    ensure!(!roots.is_empty(), "no Python dependencies to lock");
    let tmp = tempfile::tempdir()?;
    let input = tmp.path().join("requirements.in");
    fs::write(
        &input,
        roots
            .iter()
            .map(ToString::to_string)
            .collect::<Vec<_>>()
            .join("\n"),
    )?;
    run(
        index,
        options,
        "compile",
        &[
            "--generate-hashes",
            "--no-header",
            "--no-annotate",
            path(&input)?,
        ],
    )
    .await
}

// Accept the data emitted by lock, never requirements directives, URLs,
// editable packages or additional index settings.
fn validate_lock(roots: &[Requirement], contents: &str) -> Result<()> {
    let mut pins = HashMap::new();
    for line in contents.replace("\\\n", " ").lines() {
        let mut fields = line.split_whitespace();
        let Some(pin) = fields.next() else { continue };
        let (name, version) = pin
            .split_once("==")
            .context("expected an exact wheel pin")?;
        let name: PackageName = name.parse()?;
        let version: Version = version.parse()?;
        ensure!(
            pins.insert(name.clone(), version).is_none(),
            "duplicate pin for {name}"
        );
        let mut hashes = 0;
        for token in fields {
            let hash = token
                .strip_prefix("--hash=sha256:")
                .context("expected a SHA-256 pin")?;
            ensure!(
                hash.len() == 64 && hash.bytes().all(|b| b.is_ascii_hexdigit()),
                "invalid wheel hash"
            );
            hashes += 1;
        }
        ensure!(hashes > 0, "missing wheel hash for {name}");
    }
    for root in roots {
        // uv evaluates environment markers for the selected interpreter.
        if !root.marker.is_true() {
            continue;
        }
        let version = pins
            .get(&root.name)
            .with_context(|| format!("lock does not contain {root}"))?;
        if let Some(VersionOrUrl::VersionSpecifier(specifiers)) = &root.version_or_url {
            ensure!(specifiers.contains(version), "lock does not satisfy {root}");
        }
    }
    Ok(())
}

pub async fn install(
    index: &str,
    options: &Options,
    lock: &Path,
    dir: &Path,
    roots: &[Requirement],
    expected_hash: Option<&str>,
) -> Result<String> {
    let contents = fs::read_to_string(lock)?;
    let digest = sha256(contents.as_bytes());
    ensure!(
        expected_hash.is_none_or(|pin| pin == digest),
        "wheel lock SHA-256 mismatch"
    );
    validate_lock(roots, &contents)?;
    let requirements = dir.join("requirements.txt");
    fs::write(&requirements, &contents)?;
    let site = dir.join("site");
    run(
        index,
        options,
        "install",
        &[
            "--require-hashes",
            "--link-mode",
            "copy",
            "--target",
            path(&site)?,
            "--requirements",
            path(&requirements)?,
        ],
    )
    .await?;
    Ok(digest)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lock_pins_the_root_and_every_dependency() {
        let roots = requirements("Demo_UDF", "1.0").unwrap();
        let hash = format!("--hash=sha256:{}", "a".repeat(64));
        let root = format!("demo-udf==1.0 {hash}");
        let pins = format!("{root}\nhelper==2 {hash}");
        assert!(validate_lock(&roots, &pins).is_ok());
        for bad in [
            pins.replace("==1.0", "==1.1"),
            pins.replace("==2", ">=2"),
            format!("{root}\nhelper==2"),
            format!("{root}\n--index-url https://example.org"),
            format!("{root}\nhelper @ file:///tmp/src"),
            format!("{root}\nhelper==2 --hash=sha256:abc"),
        ] {
            assert!(validate_lock(&roots, &bad).is_err(), "{bad}");
        }
    }
}
