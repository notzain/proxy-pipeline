use nix::poll::{poll, PollFd, PollFlags, PollTimeout};
use proxy_core::channel::{ChannelError, InputChannel};
use proxy_core::envelope::PayloadFormat;
use proxy_core::frame::IngressFrame;
use proxy_core::pool::{BufferPool, PooledBuffer};
use std::fs;
use std::io::Read;
use std::os::fd::AsFd;
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tracing::info;

enum ActivePayload {
    Pooled(PooledBuffer),
    Owned(Vec<u8>),
}

pub struct UdsInputChannel {
    name: String,
    socket_path: PathBuf,
    listener: UnixListener,
    client: Option<UnixStream>,
    pool: Arc<BufferPool>,

    header_buf: [u8; 8],
    header_read: usize,
    expected_len: usize,
    payload_read: usize,
    active_payload: Option<ActivePayload>,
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

        let listener = UnixListener::bind(&socket_path)?;
        listener.set_nonblocking(true)?;
        let _ = nix::sys::socket::setsockopt(
            &listener,
            nix::sys::socket::sockopt::RcvBuf,
            &(8 * 1024 * 1024),
        );
        info!(channel = %name, path = %socket_path.display(), "Bound UDS stream input socket");

        Ok(Self {
            name,
            socket_path,
            listener,
            client: None,
            pool: Arc::new(BufferPool::default()),
            header_buf: [0u8; 8],
            header_read: 0,
            expected_len: 0,
            payload_read: 0,
            active_payload: None,
        })
    }

    #[inline]
    pub fn socket_path(&self) -> &Path {
        &self.socket_path
    }

    fn reset_partial(&mut self) {
        self.header_read = 0;
        self.expected_len = 0;
        self.payload_read = 0;
        self.active_payload = None;
    }

    fn close_client(&mut self) {
        self.reset_partial();
        self.client = None;
    }

    fn try_accept(&mut self) -> bool {
        match self.listener.accept() {
            Ok((stream, _)) => {
                let _ = stream.set_nonblocking(true);
                let _ = nix::sys::socket::setsockopt(
                    &stream,
                    nix::sys::socket::sockopt::RcvBuf,
                    &(8 * 1024 * 1024),
                );
                self.client = Some(stream);
                true
            }
            Err(_) => false,
        }
    }

    fn wait_readable(fd: std::os::fd::BorrowedFd<'_>, deadline: Option<Instant>, received: usize) -> bool {
        let timeout_ms: u16 = if received > 0 {
            0
        } else {
            match deadline {
                None => return true,
                Some(dl) => {
                    let now = Instant::now();
                    if now >= dl {
                        return false;
                    }
                    let rem = dl.duration_since(now).as_millis().max(1);
                    u16::try_from(rem).unwrap_or(u16::MAX)
                }
            }
        };

        let mut pfds = [PollFd::new(fd, PollFlags::POLLIN)];
        match poll(&mut pfds, PollTimeout::from(timeout_ms)) {
            Ok(n) => n > 0,
            Err(_) => false,
        }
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

        let deadline = timeout.map(|d| Instant::now() + d);
        let mut received = 0;

        while received < frames.len() {
            if self.client.is_none() && !self.try_accept() {
                if received > 0 {
                    return Ok(received);
                }
                if !Self::wait_readable(self.listener.as_fd(), deadline, received) || !self.try_accept() {
                    return Err(ChannelError::Timeout);
                }
            }

            if self.header_read < 8 {
                let read_res = {
                    let stream = self.client.as_mut().unwrap();
                    stream.read(&mut self.header_buf[self.header_read..8])
                };
                match read_res {
                    Ok(0) => {
                        self.close_client();
                        if received > 0 {
                            return Ok(received);
                        }
                        continue;
                    }
                    Ok(n) => {
                        self.header_read += n;
                        if self.header_read < 8 {
                            continue;
                        }
                        if &self.header_buf[0..4] != b"UDS1" {
                            self.close_client();
                            if received > 0 {
                                return Ok(received);
                            }
                            continue;
                        }
                        self.expected_len = u32::from_be_bytes([
                            self.header_buf[4],
                            self.header_buf[5],
                            self.header_buf[6],
                            self.header_buf[7],
                        ]) as usize;
                        self.payload_read = 0;

                        if self.expected_len == 0 {
                            frames[received].assign_owned(Vec::new(), PayloadFormat::Enveloped);
                            received += 1;
                            self.header_read = 0;
                            continue;
                        }

                        if self.expected_len <= self.pool.block_size() {
                            if let Some(buf) = self.pool.acquire() {
                                self.active_payload = Some(ActivePayload::Pooled(buf));
                            } else {
                                self.active_payload = Some(ActivePayload::Owned(vec![0u8; self.expected_len]));
                            }
                        } else {
                            self.active_payload = Some(ActivePayload::Owned(vec![0u8; self.expected_len]));
                        }
                    }
                    Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
                    Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                        if received > 0 {
                            return Ok(received);
                        }
                        let fd = self.client.as_ref().unwrap().as_fd();
                        if !Self::wait_readable(fd, deadline, received) {
                            return Err(ChannelError::Timeout);
                        }
                        continue;
                    }
                    Err(_) => {
                        self.close_client();
                        if received > 0 {
                            return Ok(received);
                        }
                        continue;
                    }
                }
            }

            let read_res = {
                let stream = self.client.as_mut().unwrap();
                let target: &mut [u8] = match self.active_payload.as_mut().unwrap() {
                    ActivePayload::Pooled(buf) => &mut buf.as_mut_slice()[self.payload_read..self.expected_len],
                    ActivePayload::Owned(vec) => &mut vec[self.payload_read..self.expected_len],
                };
                stream.read(target)
            };

            match read_res {
                Ok(0) => {
                    self.close_client();
                    if received > 0 {
                        return Ok(received);
                    }
                }
                Ok(n) => {
                    self.payload_read += n;
                    if self.payload_read < self.expected_len {
                        continue;
                    }
                    match self.active_payload.take().unwrap() {
                        ActivePayload::Pooled(mut buf) => {
                            buf.set_len(self.expected_len);
                            frames[received].assign_pooled(buf, PayloadFormat::Enveloped);
                        }
                        ActivePayload::Owned(vec) => {
                            frames[received].assign_owned(vec, PayloadFormat::Enveloped);
                        }
                    }
                    received += 1;
                    self.header_read = 0;
                    self.expected_len = 0;
                    self.payload_read = 0;
                }
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                    if received > 0 {
                        return Ok(received);
                    }
                    let fd = self.client.as_ref().unwrap().as_fd();
                    if !Self::wait_readable(fd, deadline, received) {
                        return Err(ChannelError::Timeout);
                    }
                }
                Err(_) => {
                    self.close_client();
                    if received > 0 {
                        return Ok(received);
                    }
                }
            }
        }

        Ok(received)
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

        tx.send(b"stream1").unwrap();
        tx.send_vectored(&[IoSlice::new(b"stream"), IoSlice::new(b"2")])
            .unwrap();

        let mut frames = [IngressFrame::empty(), IngressFrame::empty()];
        let cnt = rx
            .receive_batch(&mut frames, Some(Duration::from_millis(200)))
            .unwrap();
        assert_eq!(cnt, 2);
        assert_eq!(frames[0].payload(), b"stream1");
        assert_eq!(frames[1].payload(), b"stream2");
    }

    #[test]
    fn test_uds_oversized_payload() {
        let path = std::env::temp_dir().join(format!(
            "proxy_uds_jumbo_test_{}_{}.sock",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));

        let mut rx = UdsInputChannel::bind("in", &path).unwrap();
        let tx = UdsOutputChannel::connect("out", &path).unwrap();

        let payload = vec![b'Z'; 256 * 1024];
        let payload_clone = payload.clone();
        let sender = std::thread::spawn(move || {
            tx.send(&payload_clone).unwrap();
        });

        let mut frames = [IngressFrame::empty()];
        let cnt = rx
            .receive_batch(&mut frames, Some(Duration::from_millis(2000)))
            .unwrap();
        sender.join().unwrap();

        assert_eq!(cnt, 1);
        assert_eq!(frames[0].payload(), payload.as_slice());
    }
}
