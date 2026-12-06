//! Shared outbound HTTP client.
//!
//! One client per process keeps connection pooling and TLS sessions warm. The
//! client is built without a cookie store (reqwest's default) so nothing is
//! ever persisted or replayed upstream.

use std::time::Duration;
use thiserror::Error;

#[derive(Debug, Error)]
pub enum HttpError {
    #[error("request failed: {0}")]
    Request(String),
    #[error("unexpected status {0}")]
    Status(u16),
    #[error("response body exceeded limit")]
    TooLarge,
}

/// A shared, privacy-preserving HTTP client with a hard body-size cap.
pub struct HttpClient {
    client: reqwest::Client,
    max_body_bytes: usize,
}

impl HttpClient {
    pub fn new(
        connect_timeout: Duration,
        max_body_bytes: usize,
        proxy: Option<&str>,
    ) -> Result<Self, HttpError> {
        let mut builder = reqwest::Client::builder()
            .connect_timeout(connect_timeout)
            .pool_max_idle_per_host(8)
            .redirect(reqwest::redirect::Policy::limited(3))
            .user_agent(concat!("Lethe/", env!("CARGO_PKG_VERSION")));

        if let Some(p) = proxy {
            let proxy = reqwest::Proxy::all(p).map_err(|e| HttpError::Request(e.to_string()))?;
            builder = builder.proxy(proxy);
        }

        let client = builder
            .build()
            .map_err(|e| HttpError::Request(e.to_string()))?;

        Ok(Self {
            client,
            max_body_bytes,
        })
    }

    pub fn client(&self) -> &reqwest::Client {
        &self.client
    }

    pub fn max_body_bytes(&self) -> usize {
        self.max_body_bytes
    }

    /// Read a response body, aborting if it grows past the configured cap.
    pub async fn read_capped(&self, response: reqwest::Response) -> Result<String, HttpError> {
        use futures::StreamExt;

        let mut stream = response.bytes_stream();
        let mut buf: Vec<u8> = Vec::new();
        while let Some(chunk) = stream.next().await {
            let chunk = chunk.map_err(|e| HttpError::Request(e.to_string()))?;
            if buf.len() + chunk.len() > self.max_body_bytes {
                return Err(HttpError::TooLarge);
            }
            buf.extend_from_slice(&chunk);
        }
        Ok(String::from_utf8_lossy(&buf).into_owned())
    }

    /// Convenience GET that enforces success status and the body cap.
    pub async fn get_text(&self, url: &str) -> Result<String, HttpError> {
        let response = self
            .client
            .get(url)
            .send()
            .await
            .map_err(|e| HttpError::Request(e.to_string()))?;
        let status = response.status();
        if !status.is_success() {
            return Err(HttpError::Status(status.as_u16()));
        }
        self.read_capped(response).await
    }
}
