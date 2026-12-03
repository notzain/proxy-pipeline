use proxy_core::channel::{ChannelError, OutputChannel};
use std::io::{IoSlice, Write};
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use tracing::info;

pub struct UdsOutputChannel {
    name: String,
    dest_path: PathBuf,
    stream: Mutex<Option<UnixStream>>,
}

impl UdsOutputChannel {
    pub fn connect<P: AsRef<Path>>(name: impl Into<String>, dest_path: P) -> Result<Self, ChannelError> {
        let name = name.into();
        let dest_path = dest_path.as_ref().to_path_buf();

        let stream = Self::open_stream(&dest_path);
        if stream.is_some() {
            info!(channel = %name, dest = %dest_path.display(), "Connected UDS stream output socket");
        } else {
            info!(channel = %name, dest = %dest_path.display(), "Deferred initial connect for UDS stream output socket");
        }

        Ok(Self {
            name,
            dest_path,
            stream: Mutex::new(stream),
        })
    }

    fn open_stream(dest_path: &Path) -> Option<UnixStream> {
        let stream = UnixStream::connect(dest_path).ok()?;
        let _ = nix::sys::socket::setsockopt(
            &stream,
            nix::sys::socket::sockopt::SndBuf,
            &(8 * 1024 * 1024),
        );
        Some(stream)
    }

    /// Destination path of the connected peer socket.
    #[inline]
    pub fn dest_path(&self) -> &Path {
        &self.dest_path
    }

    fn write_all_iov(stream: &mut UnixStream, mut slices: Vec<IoSlice<'_>>) -> std::io::Result<()> {
        let mut idx = 0;
        let mut offset = 0;
        while idx < slices.len() {
            let mut active = Vec::with_capacity(slices.len() - idx);
            active.push(IoSlice::new(&slices[idx][offset..]));
            for s in &slices[idx + 1..] {
                active.push(*s);
            }
            match stream.write_vectored(&active) {
                Ok(0) => {
                    return Err(std::io::Error::new(
                        std::io::ErrorKind::WriteZero,
                        "UDS stream closed while writing",
                    ));
                }
                Ok(mut written) => {
                    while idx < slices.len() && written > 0 {
                        let rem = slices[idx].len() - offset;
                        if written < rem {
                            offset += written;
                            written = 0;
                        } else {
                            written -= rem;
                            idx += 1;
                            offset = 0;
                        }
                    }
                }
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(e),
            }
            slices.truncate(slices.len());
        }
        Ok(())
    }

    fn send_slices(&self, bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError> {
        let total_len: usize = bufs.iter().map(|b| b.len()).sum();
        let len_u32 = u32::try_from(total_len).map_err(|_| {
            ChannelError::Io(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "UDS frame exceeds 4 GiB limit",
            ))
        })?;
        let mut header = [0u8; 8];
        header[0..4].copy_from_slice(b"UDS1");
        header[4..8].copy_from_slice(&len_u32.to_be_bytes());

        let mut guard = self.stream.lock().unwrap();
        for attempt in 0..2 {
            if guard.is_none() {
                *guard = Self::open_stream(&self.dest_path);
            }
            let Some(stream) = guard.as_mut() else {
                return Err(ChannelError::Io(std::io::Error::new(
                    std::io::ErrorKind::NotFound,
                    format!("Destination UDS path '{}' not ready", self.dest_path.display()),
                )));
            };

            let mut slices = Vec::with_capacity(bufs.len() + 1);
            slices.push(IoSlice::new(&header));
            slices.extend_from_slice(bufs);

            match Self::write_all_iov(stream, slices) {
                Ok(()) => return Ok(total_len),
                Err(e)
                    if attempt == 0
                        && matches!(
                            e.kind(),
                            std::io::ErrorKind::BrokenPipe
                                | std::io::ErrorKind::ConnectionReset
                                | std::io::ErrorKind::WriteZero
                        ) =>
                {
                    *guard = None;
                }
                Err(e) => {
                    *guard = None;
                    return Err(ChannelError::Io(e));
                }
            }
        }

        Err(ChannelError::Io(std::io::Error::new(
            std::io::ErrorKind::BrokenPipe,
            "Failed to reconnect UDS stream",
        )))
    }
}

impl OutputChannel for UdsOutputChannel {
    fn name(&self) -> &str {
        &self.name
    }

    fn is_ready(&self) -> bool {
        let mut guard = self.stream.lock().unwrap();
        if guard.is_some() {
            return true;
        }
        *guard = Self::open_stream(&self.dest_path);
        guard.is_some()
    }

    fn send(&self, data: &[u8]) -> Result<usize, ChannelError> {
        self.send_slices(&[IoSlice::new(data)])
    }

    fn send_vectored(&self, bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError> {
        self.send_slices(bufs)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::input::UdsInputChannel;
    use std::time::Duration;

    #[test]
    fn test_uds_output_readiness_tracks_bound_input() {
        let path = std::env::temp_dir().join(format!(
            "proxy_uds_ready_test_{}_{}.sock",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_file(&path);

        let tx = UdsOutputChannel::connect("out", &path).unwrap();
        assert!(!tx.is_ready());
        assert!(!tx.wait_until_ready(Duration::from_millis(15)));

        let bind_path = path.clone();
        let binder = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(20));
            let _rx = UdsInputChannel::bind("in", &bind_path).unwrap();
            std::thread::sleep(Duration::from_millis(100));
        });

        assert!(tx.wait_until_ready(Duration::from_millis(500)));
        assert!(tx.is_ready());

        binder.join().unwrap();
        let _ = std::fs::remove_file(&path);
    }
}
