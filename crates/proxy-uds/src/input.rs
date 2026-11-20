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
