//! The echo server: `echo <port>`, one task per connection on a current-thread runtime.
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpListener;

#[tokio::main(flavor = "current_thread")]
async fn main() -> std::io::Result<()> {
    let port: u16 = std::env::args().nth(1).and_then(|a| a.parse().ok()).unwrap_or(0);
    let server = TcpListener::bind(("127.0.0.1", port)).await?;
    loop {
        let (mut conn, _) = server.accept().await?;
        tokio::spawn(async move {
            let mut buffer = vec![0u8; 1024];
            loop {
                match conn.read(&mut buffer).await {
                    Ok(0) | Err(_) => return,
                    Ok(n) => {
                        if conn.write_all(&buffer[..n]).await.is_err() {
                            return;
                        }
                    }
                }
            }
        });
    }
}
