use proxy_core::channel::{ChannelError, InputChannel};
use std::fs;
use std::os::unix::net::UnixDatagram;
use std::path::{Path, PathBuf};
use std::time::Duration;
use tracing::info;

pub struct UdsInputChannel {
    name: String,
    socket_path: PathBuf,
    socket: UnixDatagram,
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
        let _ = nix::sys::socket::setsockopt(&socket, nix::sys::socket::sockopt::RcvBuf, &(8 * 1024 * 1024));
        info!(channel = %name, path = %socket_path.display(), "Bound UDS input datagram socket");

        Ok(Self {
            name,
            socket_path,
            socket,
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

    fn receive(&mut self, buffer: &mut [u8], timeout: Option<Duration>) -> Result<usize, ChannelError> {
        self.socket.set_read_timeout(timeout)?;
        match self.socket.recv(buffer) {
            Ok(bytes) => Ok(bytes),
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock || e.kind() == std::io::ErrorKind::TimedOut => {
                Err(ChannelError::Timeout)
            }
            Err(e) => Err(ChannelError::Io(e)),
        }
    }

    fn receive_batch(
        &mut self,
        slots: &mut [proxy_core::slot::BufferSlot<'_>],
        timeout: Option<Duration>,
    ) -> Result<usize, ChannelError> {
        let max_count = slots.len();
        if max_count == 0 {
            return Ok(0);
        }

        for slot in slots.iter_mut() {
            slot.reset();
        }

        // 1. Initial blocking receive for the first datagram with requested timeout
        let first_read = self.receive(slots[0].buffer, timeout)?;
        slots[0].size = first_read;
        let mut count = 1;

        if max_count == 1 {
            return Ok(1);
        }

        // 2. Speculative non-blocking drain for subsequent datagrams already in socket buffer
        let _ = self.socket.set_nonblocking(true);
        while count < max_count {
            match self.socket.recv(slots[count].buffer) {
                Ok(bytes) => {
                    slots[count].size = bytes;
                    count += 1;
                }
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                    break;
                }
                Err(e) => {
                    tracing::warn!(channel = %self.name, error = %e, received = count, "UDS non-blocking batch drain interrupted");
                    break;
                }
            }
        }
        let _ = self.socket.set_nonblocking(false);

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
    use proxy_core::slot::BufferSlot;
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
        tx.send_vectored(&[IoSlice::new(b"dgram"), IoSlice::new(b"2")]).unwrap();

        let mut b1 = [0u8; 64];
        let mut b2 = [0u8; 64];
        let mut slots = [BufferSlot::new(&mut b1), BufferSlot::new(&mut b2)];
        let cnt = rx.receive_batch(&mut slots, Some(Duration::from_millis(200))).unwrap();
        assert_eq!(cnt, 2);
        assert_eq!(slots[0].filled_bytes(), b"dgram1");
        assert_eq!(slots[1].filled_bytes(), b"dgram2");
    }
}
