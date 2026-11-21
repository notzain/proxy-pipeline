use proxy_core::channel::{ChannelError, OutputChannel};
use std::io::IoSlice;
use std::os::fd::AsRawFd;
use std::os::unix::net::UnixDatagram;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use tracing::info;

pub struct UdsOutputChannel {
    name: String,
    dest_path: PathBuf,
    socket: UnixDatagram,
    connected: AtomicBool,
}

impl UdsOutputChannel {
    pub fn connect<P: AsRef<Path>>(name: impl Into<String>, dest_path: P) -> Result<Self, ChannelError> {
        let name = name.into();
        let dest_path = dest_path.as_ref().to_path_buf();

        let socket = UnixDatagram::unbound()?;
        let _ = nix::sys::socket::setsockopt(
            &socket,
            nix::sys::socket::sockopt::SndBuf,
            &(8 * 1024 * 1024),
        );
        let connected = socket.connect(&dest_path).is_ok();

        if connected {
            info!(channel = %name, dest = %dest_path.display(), "Connected UDS output datagram socket");
        } else {
            info!(channel = %name, dest = %dest_path.display(), "Deferred initial connect for UDS output socket");
        }

        Ok(Self {
            name,
            dest_path,
            socket,
            connected: AtomicBool::new(connected),
        })
    }

    /// Destination path of the connected peer socket.
    #[inline]
    pub fn dest_path(&self) -> &Path {
        &self.dest_path
    }

    fn ensure_connected(&self) -> Result<(), ChannelError> {
        if self.connected.load(Ordering::Relaxed) {
            return Ok(());
        }
        if self.socket.connect(&self.dest_path).is_ok() {
            self.connected.store(true, Ordering::Relaxed);
            return Ok(());
        }
        Err(ChannelError::Io(std::io::Error::new(
            std::io::ErrorKind::NotFound,
            format!("Destination UDS path '{}' not ready", self.dest_path.display()),
        )))
    }

    fn send_with_retry<F>(&self, mut op: F) -> Result<usize, ChannelError>
    where
        F: FnMut() -> std::io::Result<usize>,
    {
        self.ensure_connected()?;
        for retry in 0..64u32 {
            match op() {
                Ok(bytes) => return Ok(bytes),
                Err(e)
                    if e.kind() == std::io::ErrorKind::NotFound
                        || e.kind() == std::io::ErrorKind::ConnectionRefused =>
                {
                    self.connected.store(false, Ordering::Relaxed);
                    return Err(ChannelError::Io(e));
                }
                Err(e)
                    if (e.kind() == std::io::ErrorKind::WouldBlock
                        || e.raw_os_error() == Some(nix::errno::Errno::ENOBUFS as i32))
                        && retry < 63 =>
                {
                    if retry < 16 {
                        std::hint::spin_loop();
                    } else {
                        std::thread::yield_now();
                    }
                }
                Err(e) => return Err(ChannelError::Io(e)),
            }
        }
        Err(ChannelError::Timeout)
    }
}

impl OutputChannel for UdsOutputChannel {
    fn name(&self) -> &str {
        &self.name
    }

    fn send(&self, data: &[u8]) -> Result<usize, ChannelError> {
        self.send_with_retry(|| self.socket.send(data))
    }

    fn send_vectored(&self, bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError> {
        self.send_with_retry(|| {
            nix::sys::socket::sendmsg::<()>(
                self.socket.as_raw_fd(),
                bufs,
                &[],
                nix::sys::socket::MsgFlags::empty(),
                None,
            )
            .map_err(|errno| std::io::Error::from_raw_os_error(errno as i32))
        })
    }
}
