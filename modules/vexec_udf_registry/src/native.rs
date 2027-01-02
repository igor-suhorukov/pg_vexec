// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
use std::env;
use std::path::Path;
use std::time::Duration;

use anyhow::{Result, bail, ensure};
use futures_util::TryStreamExt;
use oci_client::client::{ClientConfig, ClientProtocol};
use oci_client::secrets::RegistryAuth;
use oci_client::{Client, Reference};
use sha2::{Digest, Sha256};
use tokio::io::AsyncWriteExt;

use crate::{Source, url};

const LIMIT: u64 = 128 * 1024 * 1024;
const TIMEOUT: Duration = Duration::from_secs(60);

fn explicit_reference(value: &str) -> Result<Reference> {
    let image: Reference = value.parse()?;
    // OCI shorthand like "intranet/bits" would silently send a request
    // intended for a private registry to Docker Hub.
    ensure!(
        value
            .split_once('/')
            .is_some_and(|(host, _)| host == image.registry() || host == image.resolve_registry()),
        "use a fully qualified registry host or host:port in the OCI reference"
    );
    Ok(image)
}

fn credentials() -> Result<RegistryAuth> {
    match (
        env::var("VEXEC_REGISTRY_USER").ok(),
        env::var("VEXEC_REGISTRY_PASSWORD").ok(),
        env::var("VEXEC_REGISTRY_TOKEN").ok(),
    ) {
        (None, None, None) => Ok(RegistryAuth::Anonymous),
        (Some(user), Some(password), None) => Ok(RegistryAuth::Basic(user, password)),
        (None, None, Some(token)) => Ok(RegistryAuth::Bearer(token)),
        _ => bail!(
            "supply either VEXEC_REGISTRY_USER and VEXEC_REGISTRY_PASSWORD or VEXEC_REGISTRY_TOKEN"
        ),
    }
}

// Bound the actual stream even if the registry omits or understates its size.
struct Library {
    file: tokio::fs::File,
    hash: Sha256,
    size: u64,
}

impl Library {
    async fn append(&mut self, chunk: &[u8]) -> Result<()> {
        self.size += chunk.len() as u64;
        ensure!(self.size <= LIMIT, "library exceeds 128 MiB");
        self.hash.update(chunk);
        self.file.write_all(chunk).await?;
        Ok(())
    }

    async fn oci(&mut self, reference: &str, sha: &str, http: bool) -> Result<()> {
        let image = explicit_reference(reference)?;
        let mut config = ClientConfig {
            connect_timeout: Some(TIMEOUT),
            read_timeout: Some(TIMEOUT),
            ..Default::default()
        };
        if http && image.registry().starts_with("127.0.0.1:") {
            config.protocol = ClientProtocol::Http;
        }
        let client = Client::try_from(config)?;
        let (manifest, _) = client.pull_image_manifest(&image, &credentials()?).await?;
        let [layer] = manifest.layers.as_slice() else {
            bail!("expected one OCI library layer");
        };
        ensure!(
            matches!(
                layer.media_type.as_str(),
                "application/octet-stream" | "application/vnd.pg-vexec.udf.v1"
            ),
            "unexpected OCI layer media type"
        );
        ensure!(
            layer.digest == format!("sha256:{sha}"),
            "OCI layer does not match pinned SHA-256"
        );
        ensure!(
            (1..=LIMIT as i64).contains(&layer.size),
            "invalid OCI layer size"
        );
        // Address only the registry blob, ignoring alternate descriptor URLs.
        let mut stream = client
            .pull_blob_stream(&image, layer.digest.as_str())
            .await?
            .stream;
        while let Some(chunk) = stream.try_next().await? {
            self.append(&chunk).await?;
        }
        ensure!(self.size == layer.size as u64, "OCI layer size mismatch");
        Ok(())
    }

    async fn raw(&mut self, location: &str, http: bool) -> Result<()> {
        let client = reqwest::Client::builder()
            .timeout(TIMEOUT)
            .redirect(reqwest::redirect::Policy::none())
            .build()?;
        let request = client.get(url(location, http)?);
        let request = match credentials()? {
            RegistryAuth::Anonymous => request,
            RegistryAuth::Basic(user, password) => request.basic_auth(user, Some(password)),
            RegistryAuth::Bearer(token) => request.bearer_auth(token),
        };
        let mut response = request.send().await?;
        ensure!(
            response.status() == reqwest::StatusCode::OK,
            "Nexus Raw returned {}",
            response.status()
        );
        while let Some(chunk) = response.chunk().await? {
            self.append(&chunk).await?;
        }
        Ok(())
    }
}

pub async fn download(source: &Source, http: bool, dir: &Path) -> Result<String> {
    let expected = match source {
        Source::Oci { sha256, .. } | Source::NexusRaw { sha256, .. } => sha256,
        _ => unreachable!(),
    };
    ensure!(
        expected.len() == 64
            && expected
                .bytes()
                .all(|b| b.is_ascii_hexdigit() && !b.is_ascii_uppercase()),
        "expected lowercase SHA-256"
    );
    let mut output = Library {
        file: tokio::fs::File::create_new(dir.join("udf.so")).await?,
        hash: Sha256::new(),
        size: 0,
    };
    match source {
        Source::Oci { reference, .. } => output.oci(reference, expected, http).await?,
        Source::NexusRaw { url, .. } => output.raw(url, http).await?,
        _ => unreachable!(),
    }
    output.file.flush().await?;
    ensure!(
        output.size != 0 && hex::encode(output.hash.finalize()) == *expected,
        "library SHA-256 mismatch"
    );
    Ok(expected.clone())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn no_implicit_registry() {
        assert!(explicit_reference("bits").is_err());
        assert!(explicit_reference("internal/bits:1").is_err());
        assert!(explicit_reference("internal:5000/bits:1").is_ok());
        assert!(explicit_reference("docker.io/user/bits:1").is_ok());
        assert!(explicit_reference("ghcr.io/team/bits:1").is_ok());
    }
}
