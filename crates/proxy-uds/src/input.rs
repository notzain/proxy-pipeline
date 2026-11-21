use nix::sys::socket::{recv, MsgFlags};
use proxy_core::channel::{ChannelError, InputChannel};
use proxy_core::envelope::PayloadFormat;
use proxy_core::frame::IngressFrame;
use proxy_core::pool_window::StagedPoolWindow;
use std::fs;
use std::os::fd::AsRawFd;
use std::os::unix::net::UnixDatagram;
use std::path::{Path, PathBuf};
use std::time::Duration;
use tracing::info;

pub struct UdsInputChannel {
    name: String,
    socket_path: PathBuf,
    socket: UnixDatagram,
    pool_window: StagedPoolWindow<64>,
    last_timeout: Option<Option<Duration>>,
}

impl UdsInputChannel {
    pub fn bind<P: AsRef<Path>>(name: impl Into<String>, path: P) -> Result<Self, ChannelError> {
        let name = name.into();
        let socket_path = path.as_ref().to_path_buf();

        if let Some(parent) = socket_path.parent() {
            if !parent.exists() {
                fs::create_dir_all(parent)?;
            }
        }

        if socket_path.exists() {
            let _ = fs::remove_file(&socket_path);
        }

        let socket = UnixDatagram::bind(&socket_path)?;
        // Match C++ UdsInputChannel 8 MB receive buffer for bursty datagram traffic
        let _ = nix::sys::socket::setsockopt(
            &socket,
            nix::sys::socket::sockopt::RcvBuf,
            &(8 * 1024 * 1024),
        );
        info!(channel = %name, path = %socket_path.display(), "Bound UDS input datagram socket");

        Ok(Self {
            name,
            socket_path,
            socket,
            pool_window: StagedPoolWindow::with_default_pool(),
            last_timeout: None,
        })
    }

    #[inline]
    pub fn socket_path(&self) -> &Path {
        &self.socket_path
    }
}

impl InputChannel for UdsInputChannel {
    fn name(&self) -> &str {
        &self.name
    }

    fn receive_batch(
        &mut self,
        frames: &mut [IngressFrame],
        timeout: Option<Duration>,
    ) -> Result<usize, ChannelError> {
        if frames.is_empty() {
            return Ok(0);
        }

        let batch_size = self.pool_window.prepare(frames.len());
        if batch_size == 0 {
            return Err(ChannelError::Timeout);
        }

        if self.last_timeout != Some(timeout) {
            self.socket.set_read_timeout(timeout)?;
            self.last_timeout = Some(timeout);
        }

        // 1. Initial receive respecting timeout for the first datagram (100% safe Rust)
        let first_bytes = match self.socket.recv(self.pool_window.writable_mut(0)) {
            Ok(bytes) => bytes,
            Err(e)
                if e.kind() == std::io::ErrorKind::WouldBlock
                    || e.kind() == std::io::ErrorKind::TimedOut =>
            {
                return Err(ChannelError::Timeout);
            }
            Err(e) => return Err(ChannelError::Io(e)),
        };

        let first_buf = self.pool_window.take_populated(0, first_bytes);
        frames[0].assign_pooled(first_buf, PayloadFormat::Enveloped);
        let mut count = 1;

        // 2. Speculative non-blocking drain via MSG_DONTWAIT (zero fcntl syscalls)
        let fd = self.socket.as_raw_fd();
        while count < batch_size {
            match recv(fd, self.pool_window.writable_mut(count), MsgFlags::MSG_DONTWAIT) {
                Ok(bytes) => {
                    let buf = self.pool_window.take_populated(count, bytes);
                    frames[count].assign_pooled(buf, PayloadFormat::Enveloped);
                    count += 1;
                }
                Err(nix::errno::Errno::EAGAIN) => {
                    break;
                }
                Err(errno) => {
                    let e = std::io::Error::from_raw_os_error(errno as i32);
                    tracing::warn!(channel = %self.name, error = %e, received = count, "UDS non-blocking batch drain interrupted");
                    break;
                }
            }
        }

        self.pool_window.consume_first(count);
        Ok(count)
    }
}

impl Drop for UdsInputChannel {
    fn drop(&mut self) {
        if self.socket_path.exists() {
            let _ = fs::remove_file(&self.socket_path);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::output::UdsOutputChannel;
    use proxy_core::channel::OutputChannel;
    use std::io::IoSlice;

    #[test]
    fn test_uds_roundtrip_and_batch() {
        let path = std::env::temp_dir().join(format!(
            "proxy_uds_test_{}_{}.sock",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));

        let mut rx = UdsInputChannel::bind("in", &path).unwrap();
        let tx = UdsOutputChannel::connect("out", &path).unwrap();

        tx.send(b"dgram1").unwrap();
        tx.send_vectored(&[IoSlice::new(b"dgram"), IoSlice::new(b"2")])
            .unwrap();

        let mut frames = [IngressFrame::empty(), IngressFrame::empty()];
        let cnt = rx
            .receive_batch(&mut frames, Some(Duration::from_millis(200)))
            .unwrap();
        assert_eq!(cnt, 2);
        assert_eq!(frames[0].payload(), b"dgram1");
        assert_eq!(frames[1].payload(), b"dgram2");
    }
}
