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

/// Probe a SOCKS5 endpoint (e.g. local Tor daemon) by performing the 2-byte
/// greeting handshake. Refuses silent fallback if the proxy is unreachable.
pub async fn probe_socks5(addr: &str, timeout: Duration) -> Result<(), HttpError> {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    let mut stream = tokio::time::timeout(timeout, tokio::net::TcpStream::connect(addr))
        .await
        .map_err(|_| HttpError::Request(format!("timed out connecting to SOCKS5 proxy {addr}")))?
        .map_err(|e| HttpError::Request(format!("cannot connect to SOCKS5 proxy {addr}: {e}")))?;

    // SOCKS5 greeting: version 5, 1 auth method, 0x00 (no authentication).
    tokio::time::timeout(timeout, stream.write_all(&[0x05, 0x01, 0x00]))
        .await
        .map_err(|_| HttpError::Request("timed out writing SOCKS5 greeting".into()))?
        .map_err(|e| HttpError::Request(format!("failed writing SOCKS5 greeting: {e}")))?;

    let mut reply = [0u8; 2];
    tokio::time::timeout(timeout, stream.read_exact(&mut reply))
        .await
        .map_err(|_| HttpError::Request("timed out reading SOCKS5 greeting reply".into()))?
        .map_err(|e| HttpError::Request(format!("failed reading SOCKS5 greeting reply: {e}")))?;

    if reply[0] != 0x05 || reply[1] == 0xff {
        return Err(HttpError::Request(format!(
            "unexpected SOCKS5 handshake response: [{:#04x}, {:#04x}]",
            reply[0], reply[1]
        )));
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    #[tokio::test]
    async fn socks5_probe_succeeds_on_valid_handshake() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap().to_string();

        tokio::spawn(async move {
            let (mut sock, _) = listener.accept().await.unwrap();
            let mut req = [0u8; 3];
            sock.read_exact(&mut req).await.unwrap();
            assert_eq!(req, [0x05, 0x01, 0x00]);
            sock.write_all(&[0x05, 0x00]).await.unwrap();
        });

        probe_socks5(&addr, Duration::from_secs(2)).await.unwrap();
    }

    #[tokio::test]
    async fn socks5_probe_fails_when_unreachable_or_bad_reply() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap().to_string();
        drop(listener);
        assert!(probe_socks5(&addr, Duration::from_millis(200))
            .await
            .is_err());

        let bad_listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let bad_addr = bad_listener.local_addr().unwrap().to_string();
        tokio::spawn(async move {
            let (mut sock, _) = bad_listener.accept().await.unwrap();
            let mut req = [0u8; 3];
            let _ = sock.read_exact(&mut req).await;
            let _ = sock.write_all(&[0x05, 0xff]).await;
        });
        assert!(probe_socks5(&bad_addr, Duration::from_secs(1))
            .await
            .is_err());
    }
}
