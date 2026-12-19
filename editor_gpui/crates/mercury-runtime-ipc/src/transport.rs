// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Cross-platform IPC stream transport with wire framing:
//! `[u32 payload_len_le][u8 flags][payload_bytes]`
//!
//! - POSIX (macOS/Linux): Unix domain socket (`UnixListener` / `UnixStream`)
//!   with `SCM_RIGHTS` file-descriptor passing via `sendmsg` / `recvmsg`.
//! - Windows: Named Pipe scaffolding (`cfg(windows)`).

use crate::protocol::{
    Envelope, FLAG_HAS_FD, MAX_PAYLOAD_BYTES, decode_envelope, encode_envelope,
};
use std::io;
use std::path::{Path, PathBuf};
use std::time::Duration;

const FRAME_HEADER_LEN: usize = 5;

#[cfg(unix)]
pub type ReceivedFd = std::os::fd::OwnedFd;
#[cfg(unix)]
pub type SendFd = std::os::fd::RawFd;

#[cfg(windows)]
pub type ReceivedFd = usize;
#[cfg(windows)]
pub type SendFd = usize;

// ============================================================================
// POSIX implementation (macOS / Linux)
// ============================================================================

#[cfg(unix)]
mod imp {
    use super::*;
    use std::io::Write;
    use std::mem::{self, MaybeUninit};
    use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
    use std::os::unix::net::{UnixListener, UnixStream};
    use std::ptr;

    /// Unix domain socket IPC server listener. Removes the socket path on drop.
    pub struct IpcListener {
        listener: UnixListener,
        endpoint: PathBuf,
    }

    impl IpcListener {
        pub fn bind(path: impl AsRef<Path>) -> io::Result<Self> {
            let endpoint = path.as_ref().to_path_buf();
            if endpoint.exists() {
                let _ = std::fs::remove_file(&endpoint);
            }
            if let Some(parent) = endpoint.parent()
                && !parent.as_os_str().is_empty()
            {
                std::fs::create_dir_all(parent)?;
            }
            let listener = UnixListener::bind(&endpoint)?;
            Ok(Self { listener, endpoint })
        }

        pub fn endpoint(&self) -> &Path {
            &self.endpoint
        }

        pub fn endpoint_string(&self) -> String {
            self.endpoint.to_string_lossy().into_owned()
        }

        /// Accept one incoming client connection, waiting up to `timeout`.
        pub fn accept_timeout(&self, timeout: Duration) -> io::Result<IpcStream> {
            let raw_fd = self.listener.as_raw_fd();
            let timeout_ms = timeout.as_millis().min(i32::MAX as u128) as libc::c_int;

            let deadline = std::time::Instant::now() + timeout;
            loop {
                let remaining_ms = deadline
                    .saturating_duration_since(std::time::Instant::now())
                    .as_millis()
                    .min(timeout_ms as u128) as libc::c_int;

                let mut pfd = libc::pollfd {
                    fd: raw_fd,
                    events: libc::POLLIN,
                    revents: 0,
                };
                let rc = unsafe { libc::poll(&mut pfd, 1, remaining_ms) };
                if rc < 0 {
                    let err = io::Error::last_os_error();
                    if err.kind() == io::ErrorKind::Interrupted {
                        continue;
                    }
                    return Err(err);
                }
                if rc == 0 {
                    return Err(io::Error::new(
                        io::ErrorKind::TimedOut,
                        "timed out waiting for runtime host IPC connection",
                    ));
                }
                let (stream, _) = self.listener.accept()?;
                return Ok(IpcStream { stream });
            }
        }

        pub fn accept(&self) -> io::Result<IpcStream> {
            let (stream, _) = self.listener.accept()?;
            Ok(IpcStream { stream })
        }
    }

    impl Drop for IpcListener {
        fn drop(&mut self) {
            let _ = std::fs::remove_file(&self.endpoint);
        }
    }

    /// Framed IPC stream over a POSIX Unix domain socket.
    pub struct IpcStream {
        pub(super) stream: UnixStream,
    }

    impl IpcStream {
        pub fn connect(path: impl AsRef<Path>) -> io::Result<Self> {
            let stream = UnixStream::connect(path)?;
            Ok(Self { stream })
        }

        /// Create a connected in-memory pair of IPC streams (useful for unit tests).
        pub fn pair() -> io::Result<(Self, Self)> {
            let (a, b) = UnixStream::pair()?;
            Ok((Self { stream: a }, Self { stream: b }))
        }

        pub fn set_read_timeout(&self, timeout: Option<Duration>) -> io::Result<()> {
            self.stream.set_read_timeout(timeout)
        }

        pub fn set_write_timeout(&self, timeout: Option<Duration>) -> io::Result<()> {
            self.stream.set_write_timeout(timeout)
        }

        pub fn try_clone(&self) -> io::Result<Self> {
            Ok(Self {
                stream: self.stream.try_clone()?,
            })
        }

        /// Encode and send an [`Envelope`] frame, optionally attaching a file descriptor
        /// via `SCM_RIGHTS` (`flags |= FLAG_HAS_FD`).
        pub fn send_frame(&mut self, envelope: &Envelope, fd: Option<RawFd>) -> io::Result<()> {
            let payload = encode_envelope(envelope)
                .map_err(|e| io::Error::new(io::ErrorKind::InvalidInput, e.to_string()))?;
            self.send_raw_frame(&payload, fd)
        }

        /// Send raw pre-encoded payload bytes with the 5-byte wire header and optional FD.
        pub fn send_raw_frame(&mut self, payload: &[u8], fd: Option<RawFd>) -> io::Result<()> {
            if payload.len() > MAX_PAYLOAD_BYTES {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    format!(
                        "IPC payload too large: {} > {MAX_PAYLOAD_BYTES}",
                        payload.len()
                    ),
                ));
            }

            let mut header = [0u8; FRAME_HEADER_LEN];
            header[0..4].copy_from_slice(&(payload.len() as u32).to_le_bytes());
            header[4] = if fd.is_some() { FLAG_HAS_FD } else { 0 };

            match fd {
                Some(raw_fd) => {
                    let sent = send_with_fd(self.stream.as_raw_fd(), &header, payload, raw_fd)?;
                    if sent < FRAME_HEADER_LEN {
                        self.stream.write_all(&header[sent..])?;
                        self.stream.write_all(payload)?;
                    } else {
                        let payload_sent = sent - FRAME_HEADER_LEN;
                        if payload_sent < payload.len() {
                            self.stream.write_all(&payload[payload_sent..])?;
                        }
                    }
                }
                None => {
                    self.stream.write_all(&header)?;
                    self.stream.write_all(payload)?;
                }
            }
            Ok(())
        }

        /// Receive one framed [`Envelope`] and optional `SCM_RIGHTS` file descriptor.
        pub fn recv_frame(&mut self) -> io::Result<(Envelope, Option<OwnedFd>)> {
            let (payload, fd) = self.recv_raw_frame()?;
            let envelope = decode_envelope(&payload)
                .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, e.to_string()))?;
            Ok((envelope, fd))
        }

        /// Receive raw wire payload bytes and optional `SCM_RIGHTS` file descriptor.
        pub fn recv_raw_frame(&mut self) -> io::Result<(Vec<u8>, Option<OwnedFd>)> {
            let raw_sock = self.stream.as_raw_fd();
            let mut header = [0u8; FRAME_HEADER_LEN];
            let mut attached_fd = recv_exact_with_fd(raw_sock, &mut header)?;

            let payload_len =
                u32::from_le_bytes([header[0], header[1], header[2], header[3]]) as usize;
            let flags = header[4];

            if payload_len > MAX_PAYLOAD_BYTES {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    format!("IPC frame exceeds max size: {payload_len} > {MAX_PAYLOAD_BYTES}"),
                ));
            }

            let mut payload = vec![0u8; payload_len];
            if payload_len > 0 {
                let extra_fd = recv_exact_with_fd(raw_sock, &mut payload)?;
                if attached_fd.is_none() {
                    attached_fd = extra_fd;
                }
            }

            if (flags & FLAG_HAS_FD) != 0 && attached_fd.is_none() {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "IPC frame header set FLAG_HAS_FD but no SCM_RIGHTS FD was received",
                ));
            }

            Ok((payload, attached_fd))
        }
    }

    fn send_with_fd(sock: RawFd, header: &[u8], payload: &[u8], fd: RawFd) -> io::Result<usize> {
        let mut iovs = [
            libc::iovec {
                iov_base: header.as_ptr() as *mut libc::c_void,
                iov_len: header.len(),
            },
            libc::iovec {
                iov_base: payload.as_ptr() as *mut libc::c_void,
                iov_len: payload.len(),
            },
        ];
        let iovlen = if payload.is_empty() { 1 } else { 2 };

        let cmsg_space = unsafe { libc::CMSG_SPACE(mem::size_of::<RawFd>() as u32) as usize };
        let mut ctrl_buf = vec![0u64; cmsg_space.div_ceil(mem::size_of::<u64>())];

        let mut msg: libc::msghdr = unsafe { mem::zeroed() };
        msg.msg_iov = iovs.as_mut_ptr();
        msg.msg_iovlen = iovlen as _;
        msg.msg_control = ctrl_buf.as_mut_ptr() as *mut libc::c_void;
        msg.msg_controllen = cmsg_space as _;

        unsafe {
            let cmsg = libc::CMSG_FIRSTHDR(&msg);
            if cmsg.is_null() {
                return Err(io::Error::other("CMSG_FIRSTHDR returned null"));
            }
            (*cmsg).cmsg_level = libc::SOL_SOCKET;
            (*cmsg).cmsg_type = libc::SCM_RIGHTS;
            (*cmsg).cmsg_len = libc::CMSG_LEN(mem::size_of::<RawFd>() as u32) as _;
            ptr::copy_nonoverlapping(
                &fd as *const RawFd as *const u8,
                libc::CMSG_DATA(cmsg),
                mem::size_of::<RawFd>(),
            );
            msg.msg_controllen = (*cmsg).cmsg_len;
        }

        loop {
            let n = unsafe { libc::sendmsg(sock, &msg, 0) };
            if n < 0 {
                let err = io::Error::last_os_error();
                if err.kind() == io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(err);
            }
            if n == 0 {
                return Err(io::Error::new(
                    io::ErrorKind::WriteZero,
                    "sendmsg wrote 0 bytes",
                ));
            }
            return Ok(n as usize);
        }
    }

    fn recv_exact_with_fd(sock: RawFd, buf: &mut [u8]) -> io::Result<Option<OwnedFd>> {
        let mut received_fd: Option<OwnedFd> = None;
        let mut offset = 0usize;

        let cmsg_space = unsafe { libc::CMSG_SPACE((mem::size_of::<RawFd>() * 4) as u32) as usize };
        let mut ctrl_buf = vec![0u64; cmsg_space.div_ceil(mem::size_of::<u64>())];

        while offset < buf.len() {
            let mut iov = libc::iovec {
                iov_base: buf[offset..].as_mut_ptr() as *mut libc::c_void,
                iov_len: buf.len() - offset,
            };

            let mut msg: libc::msghdr = unsafe { mem::zeroed() };
            msg.msg_iov = &mut iov;
            msg.msg_iovlen = 1;
            msg.msg_control = ctrl_buf.as_mut_ptr() as *mut libc::c_void;
            msg.msg_controllen = cmsg_space as _;

            let n = unsafe { libc::recvmsg(sock, &mut msg, 0) };
            if n < 0 {
                let err = io::Error::last_os_error();
                if err.kind() == io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(err);
            }
            if n == 0 {
                return Err(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    "IPC peer closed connection",
                ));
            }

            unsafe {
                let mut cmsg = libc::CMSG_FIRSTHDR(&msg);
                while !cmsg.is_null() {
                    if (*cmsg).cmsg_level == libc::SOL_SOCKET
                        && (*cmsg).cmsg_type == libc::SCM_RIGHTS
                    {
                        let data_ptr = libc::CMSG_DATA(cmsg);
                        let header_len = libc::CMSG_LEN(0) as usize;
                        let total_len = (*cmsg).cmsg_len as usize;
                        if total_len >= header_len {
                            let payload_bytes = total_len - header_len;
                            let fd_count = payload_bytes / mem::size_of::<RawFd>();
                            for i in 0..fd_count {
                                let mut raw_fd = MaybeUninit::<RawFd>::uninit();
                                ptr::copy_nonoverlapping(
                                    data_ptr.add(i * mem::size_of::<RawFd>()),
                                    raw_fd.as_mut_ptr() as *mut u8,
                                    mem::size_of::<RawFd>(),
                                );
                                let raw_fd = raw_fd.assume_init();
                                if raw_fd >= 0 {
                                    // Mark received FD close-on-exec defensively.
                                    let _ = libc::fcntl(raw_fd, libc::F_SETFD, libc::FD_CLOEXEC);
                                    let owned = OwnedFd::from_raw_fd(raw_fd);
                                    if received_fd.is_none() {
                                        received_fd = Some(owned);
                                    }
                                    // Extra FDs drop cleanly via OwnedFd.
                                }
                            }
                        }
                    }
                    cmsg = libc::CMSG_NXTHDR(&msg, cmsg);
                }
            }

            offset += n as usize;
        }

        Ok(received_fd)
    }
}

// ============================================================================
// Windows Named Pipe scaffolding
// ============================================================================

#[cfg(windows)]
mod imp {
    use super::*;

    /// Windows Named Pipe IPC listener scaffolding.
    pub struct IpcListener {
        endpoint: PathBuf,
    }

    impl IpcListener {
        pub fn bind(path: impl AsRef<Path>) -> io::Result<Self> {
            Ok(Self {
                endpoint: path.as_ref().to_path_buf(),
            })
        }

        pub fn endpoint(&self) -> &Path {
            &self.endpoint
        }

        pub fn endpoint_string(&self) -> String {
            self.endpoint.to_string_lossy().into_owned()
        }

        pub fn accept_timeout(&self, _timeout: Duration) -> io::Result<IpcStream> {
            Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "Windows Named Pipe IPC server accept is not yet implemented in Phase 0",
            ))
        }

        pub fn accept(&self) -> io::Result<IpcStream> {
            self.accept_timeout(Duration::from_secs(5))
        }
    }

    /// Windows Named Pipe IPC stream scaffolding.
    pub struct IpcStream;

    impl IpcStream {
        pub fn connect(_path: impl AsRef<Path>) -> io::Result<Self> {
            Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "Windows Named Pipe IPC connect is not yet implemented in Phase 0",
            ))
        }

        pub fn set_read_timeout(&self, _timeout: Option<Duration>) -> io::Result<()> {
            Ok(())
        }

        pub fn set_write_timeout(&self, _timeout: Option<Duration>) -> io::Result<()> {
            Ok(())
        }

        pub fn send_frame(&mut self, _envelope: &Envelope, _fd: Option<SendFd>) -> io::Result<()> {
            Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "Windows Named Pipe IPC send_frame is not yet implemented in Phase 0",
            ))
        }

        pub fn recv_frame(&mut self) -> io::Result<(Envelope, Option<ReceivedFd>)> {
            Err(io::Error::new(
                io::ErrorKind::Unsupported,
                "Windows Named Pipe IPC recv_frame is not yet implemented in Phase 0",
            ))
        }
    }
}

pub use imp::{IpcListener, IpcStream};

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use crate::protocol::{PingParams, PingResult, methods};
    use std::io::{Read, Seek, SeekFrom, Write};
    use std::os::fd::AsRawFd;

    #[test]
    fn frame_roundtrip_over_unix_pair() {
        let (mut tx, mut rx) = IpcStream::pair().unwrap();

        let req = Envelope::request(1, methods::PING, &PingParams { nonce: 0xdead_beef }).unwrap();
        tx.send_frame(&req, None).unwrap();

        let (got, fd) = rx.recv_frame().unwrap();
        assert_eq!(got, req);
        assert!(fd.is_none());

        let resp = Envelope::response_ok(1, &PingResult { nonce: 0xdead_beef }).unwrap();
        rx.send_frame(&resp, None).unwrap();
        let (got_resp, fd2) = tx.recv_frame().unwrap();
        assert_eq!(got_resp, resp);
        assert!(fd2.is_none());
    }

    #[test]
    fn scm_rights_fd_passing_over_unix_pair() {
        let (mut tx, mut rx) = IpcStream::pair().unwrap();

        // Create an anonymous pipe or temp file to pass across SCM_RIGHTS.
        let tmp_path =
            std::env::temp_dir().join(format!("mercury_ipc_fd_test_{}.bin", std::process::id()));
        let mut f = std::fs::OpenOptions::new()
            .create(true)
            .truncate(true)
            .read(true)
            .write(true)
            .open(&tmp_path)
            .unwrap();
        let _ = std::fs::remove_file(&tmp_path);
        f.write_all(b"mercury-scm-rights-payload").unwrap();
        f.seek(SeekFrom::Start(0)).unwrap();

        let ev = Envelope::event("FdTest", &serde_json::json!({"ok": true})).unwrap();
        tx.send_frame(&ev, Some(f.as_raw_fd())).unwrap();

        let (got, maybe_fd) = rx.recv_frame().unwrap();
        assert_eq!(got, ev);
        let owned_fd = maybe_fd.expect("expected SCM_RIGHTS fd");
        let mut recv_file = std::fs::File::from(owned_fd);
        recv_file.seek(SeekFrom::Start(0)).unwrap();
        let mut content = String::new();
        recv_file.read_to_string(&mut content).unwrap();
        assert_eq!(content, "mercury-scm-rights-payload");
    }

    #[test]
    fn rejects_oversized_payload_length_header() {
        let (mut tx, _rx) = IpcStream::pair().unwrap();
        assert!(
            tx.send_raw_frame(&vec![0u8; MAX_PAYLOAD_BYTES + 1], None)
                .is_err()
        );

        let too_big = (MAX_PAYLOAD_BYTES as u32) + 1;
        let mut bad_header = [0u8; 5];
        bad_header[0..4].copy_from_slice(&too_big.to_le_bytes());
        bad_header[4] = 0;

        let (mut a, b) = std::os::unix::net::UnixStream::pair().unwrap();
        a.write_all(&bad_header).unwrap();
        let mut wrapped = IpcStream { stream: b };
        let err = wrapped.recv_raw_frame().unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::InvalidData);
    }
}
