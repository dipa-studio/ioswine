//! IWC1 records shared with android/surface/src/common/scanout_wire.h. The NDK
//! owns the opaque gralloc record between FRAME and COMPLETE.
use crate::Result;
use std::{
    io, mem,
    os::fd::{AsRawFd, FromRawFd, OwnedFd},
    ptr,
    time::{Duration, Instant},
};
const MAGIC: u32 = 0x31435749;
const IWSC_DECLINED: u32 = 0x83;
const IO_TIMEOUT: Duration = Duration::from_secs(2);
fn deadline_after(start: Instant, timeout: Duration) -> Instant {
    start
        .checked_add(timeout)
        .unwrap_or_else(|| start + Duration::from_millis(libc::c_int::MAX as u64))
}
fn poll_timeout_ms(remaining: Duration) -> libc::c_int {
    if remaining.is_zero() {
        return 0;
    }
    let millis = remaining.as_millis();
    let rounded = if remaining.subsec_nanos() % 1_000_000 != 0 {
        millis.saturating_add(1)
    } else {
        millis
    };
    rounded.min(libc::c_int::MAX as u128) as libc::c_int
}
fn set_timeout(raw: i32, opt: libc::c_int, timeout: Duration) -> io::Result<()> {
    let mut secs = timeout.as_secs();
    let mut usecs = timeout.subsec_micros();
    if timeout.subsec_nanos() % 1_000 != 0 {
        usecs += 1;
        if usecs == 1_000_000 {
            secs = secs.saturating_add(1);
            usecs = 0;
        }
    }
    let tv = libc::timeval {
        tv_sec: secs as _,
        tv_usec: usecs as _,
    };
    if unsafe {
        libc::setsockopt(
            raw,
            libc::SOL_SOCKET,
            opt,
            (&tv as *const libc::timeval).cast(),
            mem::size_of_val(&tv) as _,
        )
    } != 0
    {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}
fn socket_timeout(fd: &OwnedFd, opt: libc::c_int) -> Duration {
    unsafe {
        let mut tv: libc::timeval = mem::zeroed();
        let mut len = mem::size_of_val(&tv) as libc::socklen_t;
        if libc::getsockopt(
            fd.as_raw_fd(),
            libc::SOL_SOCKET,
            opt,
            (&mut tv as *mut libc::timeval).cast(),
            &mut len,
        ) == 0
            && len as usize == mem::size_of_val(&tv)
            && tv.tv_sec >= 0
            && tv.tv_usec >= 0
            && (tv.tv_sec > 0 || tv.tv_usec > 0)
        {
            return Duration::from_secs(tv.tv_sec as u64)
                .saturating_add(Duration::from_micros(tv.tv_usec as u64));
        }
    }
    IO_TIMEOUT
}
fn poll_ready(fd: &OwnedFd, events: libc::c_short, deadline: Instant) -> io::Result<()> {
    loop {
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            return Err(io::Error::new(
                io::ErrorKind::TimedOut,
                "IWC1 socket timed out",
            ));
        }
        let mut p = libc::pollfd {
            fd: fd.as_raw_fd(),
            events,
            revents: 0,
        };
        let rc = unsafe { libc::poll(&mut p, 1, poll_timeout_ms(remaining)) };
        if rc > 0 {
            return Ok(());
        }
        if rc == 0 {
            return Err(io::Error::new(
                io::ErrorKind::TimedOut,
                "IWC1 socket timed out",
            ));
        }
        let err = io::Error::last_os_error();
        if err.kind() != io::ErrorKind::Interrupted {
            return Err(err);
        }
    }
}
pub(super) fn wait_fd(fd: &OwnedFd, timeout: Duration) -> Result<()> {
    let deadline = deadline_after(Instant::now(), timeout);
    loop {
        let remaining = deadline.saturating_duration_since(Instant::now());
        let mut p = libc::pollfd {
            fd: fd.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        let rc = unsafe { libc::poll(&mut p, 1, poll_timeout_ms(remaining)) };
        if rc == 1 {
            if p.revents == libc::POLLIN {
                return Ok(());
            }
            return Err("sync_file did not signal".into());
        }
        if rc == 0 {
            return Err("sync_file did not signal".into());
        }
        let err = io::Error::last_os_error();
        if err.kind() == io::ErrorKind::Interrupted {
            if Instant::now() >= deadline {
                return Err("sync_file did not signal".into());
            }
            continue;
        }
        return Err(err.into());
    }
}
fn header(op: u32, generation: u64, frame: u64, fds: u32, value: u32) -> Vec<u8> {
    let mut b = Vec::with_capacity(96);
    for v in [MAGIC, op] {
        b.extend(v.to_le_bytes());
    }
    for v in [generation, frame] {
        b.extend(v.to_le_bytes());
    }
    for v in [fds, value] {
        b.extend(v.to_le_bytes());
    }
    b
}
fn words(b: &mut Vec<u8>, values: &[u32]) {
    for v in values {
        b.extend(v.to_le_bytes());
    }
}
fn u64word(c: &mut crate::Cursor<'_>) -> Result<u64> {
    Ok(u64::from_le_bytes(c.take(8)?.try_into()?))
}
fn send(fd: &OwnedFd, bytes: &[u8], right: Option<&OwnedFd>) -> Result<()> {
    unsafe {
        let mut iov = libc::iovec {
            iov_base: bytes.as_ptr() as *mut _,
            iov_len: bytes.len(),
        };
        let mut msg: libc::msghdr = mem::zeroed();
        msg.msg_iov = &mut iov;
        msg.msg_iovlen = 1;
        let mut control = [0usize; 4];
        if let Some(right) = right {
            msg.msg_control = control.as_mut_ptr().cast();
            msg.msg_controllen = libc::CMSG_SPACE(4) as _;
            let c = libc::CMSG_FIRSTHDR(&msg);
            (*c).cmsg_level = libc::SOL_SOCKET;
            (*c).cmsg_type = libc::SCM_RIGHTS;
            (*c).cmsg_len = libc::CMSG_LEN(4) as _;
            ptr::write_unaligned(libc::CMSG_DATA(c).cast(), right.as_raw_fd());
        }
        let start = Instant::now();
        let mut deadline = None;
        loop {
            let n = libc::sendmsg(fd.as_raw_fd(), &msg, libc::MSG_NOSIGNAL);
            if n == bytes.len() as isize {
                return Ok(());
            }
            if n >= 0 {
                return Err("incomplete IWC1 send".into());
            }
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                let deadline = *deadline.get_or_insert_with(|| {
                    deadline_after(start, socket_timeout(fd, libc::SO_SNDTIMEO))
                });
                poll_ready(fd, libc::POLLOUT, deadline)?;
                continue;
            }
            return Err(err.into());
        }
    }
}
struct Reply {
    op: u32,
    generation: u64,
    frame: u64,
    bits: u32,
    released: u64,
    canvas: [u32; 2],
    latch: i64,
    fds: Vec<OwnedFd>,
}
impl Reply {
    fn declined(&self, generation: u64) -> bool {
        self.op == IWSC_DECLINED
            && self.generation == generation
            && self.frame == 0
            && self.bits == 0
            && self.released == 0
            && self.canvas == [0, 0]
            && self.latch == 0
            && self.fds.is_empty()
    }
}
fn peer_closed(fd: &OwnedFd) -> bool {
    let mut p = libc::pollfd {
        fd: fd.as_raw_fd(),
        events: libc::POLLRDHUP,
        revents: 0,
    };
    loop {
        let rc = unsafe { libc::poll(&mut p, 1, 0) };
        if rc >= 0 {
            return rc > 0 && p.revents & (libc::POLLHUP | libc::POLLRDHUP) != 0;
        }
        if io::Error::last_os_error().kind() != io::ErrorKind::Interrupted {
            return false;
        }
    }
}

#[cfg(target_os = "android")]
impl super::Output {
    pub(crate) fn revoked_during_submit(&self, error: &(dyn std::error::Error + 'static)) -> bool {
        // The NDK transfers the handle in a second packet after FRAME. Its
        // failure is a vendor status, not an io::Error. Require a real hangup.
        crate::peer_revoked(error)
            || (peer_closed(&self.peer.fd) && error.to_string().starts_with("AHB sendHandle:"))
    }

    pub(crate) fn wait_for_guest_until(
        &mut self,
        guest: &std::os::unix::net::UnixStream,
        deadline: Option<Instant>,
    ) -> Result<bool> {
        self.peer.wait_for_guest_until(guest, deadline)
    }
}
fn record<const N: usize>(fd: &OwnedFd) -> Result<([u8; N], Vec<OwnedFd>)> {
    unsafe {
        let mut bytes = [0u8; N];
        let mut control = [0usize; 8];
        let mut iov = libc::iovec {
            iov_base: bytes.as_mut_ptr().cast(),
            iov_len: bytes.len(),
        };
        let mut msg: libc::msghdr;
        let start = Instant::now();
        let mut deadline = None;
        let n = loop {
            iov.iov_len = bytes.len();
            msg = mem::zeroed();
            msg.msg_iov = &mut iov;
            msg.msg_iovlen = 1;
            msg.msg_control = control.as_mut_ptr().cast();
            msg.msg_controllen = mem::size_of_val(&control) as _;
            let n = libc::recvmsg(fd.as_raw_fd(), &mut msg, libc::MSG_CMSG_CLOEXEC);
            if n >= 0 {
                break n;
            }
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                let deadline = *deadline.get_or_insert_with(|| {
                    deadline_after(start, socket_timeout(fd, libc::SO_RCVTIMEO))
                });
                poll_ready(fd, libc::POLLIN, deadline)?;
                continue;
            }
            return Err(err.into());
        };
        let mut fds = vec![];
        let mut valid = true;
        let mut c = libc::CMSG_FIRSTHDR(&msg);
        while !c.is_null() {
            if (*c).cmsg_level == libc::SOL_SOCKET && (*c).cmsg_type == libc::SCM_RIGHTS {
                let count = ((*c).cmsg_len as usize).saturating_sub(libc::CMSG_LEN(0) as usize) / 4;
                for i in 0..count {
                    fds.push(OwnedFd::from_raw_fd(ptr::read_unaligned(
                        libc::CMSG_DATA(c).cast::<i32>().add(i),
                    )));
                }
            } else {
                valid = false;
            }
            c = libc::CMSG_NXTHDR(&msg, c);
        }
        if n == 0
            && valid
            && fds.is_empty()
            && msg.msg_flags & (libc::MSG_TRUNC | libc::MSG_CTRUNC) == 0
        {
            // IWC1 has no empty records. Do not require a separate poll to see HUP.
            return Err(io::Error::from(io::ErrorKind::UnexpectedEof).into());
        }
        if !valid || n != N as isize || msg.msg_flags & (libc::MSG_TRUNC | libc::MSG_CTRUNC) != 0 {
            return Err("incomplete IWC1 reply".into());
        }
        Ok((bytes, fds))
    }
}
fn receive(fd: &OwnedFd) -> Result<Reply> {
    let (bytes, fds) = record::<56>(fd)?;
    let mut c = crate::Cursor(&bytes);
    if c.u()? != MAGIC {
        return Err("invalid IWC1 magic".into());
    }
    let (op, generation, frame, count, bits) =
        (c.u()?, u64word(&mut c)?, u64word(&mut c)?, c.u()?, c.u()?);
    if count as usize != fds.len() || count > 2 {
        return Err("unexpected IWC1 descriptor count".into());
    }
    Ok(Reply {
        op,
        generation,
        frame,
        bits,
        released: u64word(&mut c)?,
        canvas: [c.u()?, c.u()?],
        latch: u64word(&mut c)? as i64,
        fds,
    })
}
#[cfg(any(target_os = "android", test))]
pub(super) fn headless_peer() -> Result<(Peer, OwnedFd)> {
    unsafe {
        let mut f = [-1; 2];
        if libc::socketpair(
            libc::AF_UNIX,
            libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC,
            0,
            f.as_mut_ptr(),
        ) != 0
        {
            return Err(io::Error::last_os_error().into());
        }
        let [send, recv] = f.map(|x| OwnedFd::from_raw_fd(x));
        Ok((
            Peer {
                fd: send,
                generation: 1,
                trace_latches: false,
                timeline: None,
                canvas: [64, 64],
                last: 0,
                credits: 1,
                pending: std::collections::VecDeque::with_capacity(2),
                clock: DisplayClock::default(),
            },
            recv,
        ))
    }
}
#[cfg(target_os = "android")]
pub(super) fn headless_receive(fd: &OwnedFd) -> Result<Option<OwnedFd>> {
    let (bytes, mut fds) = record::<96>(fd)?;
    let mut c = crate::Cursor(&bytes);
    let (magic, op, generation, frame, count, value) = (
        c.u()?,
        c.u()?,
        u64word(&mut c)?,
        u64word(&mut c)?,
        c.u()?,
        c.u()?,
    );
    if magic != MAGIC
        || op != 2
        || generation != 1
        || frame == 0
        || value != 0
        || count as usize != fds.len()
        || count > 1
    {
        return Err("invalid headless FRAME".into());
    }
    Ok(fds.pop())
}

struct PendingFrame {
    frame: u64,
    previous: u64,
    acknowledged: bool,
    release: Option<OwnedFd>,
}
pub(super) struct Peer {
    fd: OwnedFd,
    generation: u64,
    trace_latches: bool,
    pub(super) timeline: Option<super::timeline::Timeline>,
    canvas: [u32; 2],
    last: u64,
    credits: usize,
    // IDs that were actually sent, in source order. IDs need not be consecutive.
    // Keep acknowledged frames and their release rights in order until the
    // output actually retires them for credit or DRAIN.
    pending: std::collections::VecDeque<PendingFrame>,
    pub(super) clock: DisplayClock,
}

/// Display refresh as seen through IWC1 COMPLETE latch times (CLOCK_MONOTONIC).
/// The guest paces its capture pump on this grid instead of its own start-up
/// phase. `period_ns` is the shortest latch cadence seen recently: the panel
/// period, or a multiple of it when the guest never fills consecutive refreshes,
/// which is still a grid the guest can follow.
#[derive(Default, Clone, Copy)]
pub(crate) struct DisplayClock {
    pub(crate) latch_ns: i64,
    pub(crate) period_ns: i64,
    deltas: [i64; 32],
    count: usize,
}
impl DisplayClock {
    const MIN_PERIOD: i64 = 4_000_000; // 250 Hz
    const MAX_PERIOD: i64 = 50_000_000; // 20 Hz
    pub(crate) fn latched(&mut self, latch_ns: i64) {
        if latch_ns <= 0 {
            return;
        }
        if self.latch_ns > 0 && latch_ns > self.latch_ns {
            let d = latch_ns - self.latch_ns;
            if (Self::MIN_PERIOD / 2..=4 * Self::MAX_PERIOD).contains(&d) {
                self.deltas[self.count % self.deltas.len()] = d;
                self.count += 1;
                self.period_ns = self.estimate();
            }
        }
        if latch_ns > self.latch_ns {
            self.latch_ns = latch_ns;
        }
    }
    fn estimate(&self) -> i64 {
        let n = self.count.min(self.deltas.len());
        let recent = &self.deltas[..n];
        let Some(&unit) = recent.iter().filter(|&&d| d >= Self::MIN_PERIOD).min() else {
            return 0;
        };
        // Deltas are whole refreshes plus SurfaceFlinger wake-up jitter. Average
        // every delta, divided by its refresh count, to cancel the jitter.
        let (mut sum, mut refreshes) = (0i64, 0i64);
        for &d in recent {
            let k = (d + unit / 2) / unit;
            if k >= 1 && (d - k * unit).abs() <= unit / 4 {
                sum += d;
                refreshes += k;
            }
        }
        let p = if refreshes > 0 { sum / refreshes } else { unit };
        if (Self::MIN_PERIOD..=Self::MAX_PERIOD).contains(&p) { p } else { 0 }
    }
}
const ONE_CREDIT: u32 = 4;
const TWO_CREDITS: u32 = 4 | 0x100;
impl Peer {
    pub(super) fn credits(&self) -> usize {
        self.credits
    }
    pub(super) fn outstanding(&self) -> usize {
        self.pending.len()
    }
    /// op20 timing reply words: frames the presenter still holds (low 16
    /// bits) and its credits (high 16 bits), the latest latch and the latch
    /// cadence (0 when unknown).
    pub(crate) fn display_timing(&self) -> (u32, i64, i64) {
        let held = self.pending.len() as u32 | (self.credits as u32) << 16;
        (held, self.clock.latch_ns, self.clock.period_ns)
    }
    pub(super) fn sent(&mut self, frame: u64) -> Result<()> {
        let previous = self.pending.back().map_or(self.last, |p| p.frame);
        if frame <= previous || self.outstanding() >= self.credits {
            return Err("invalid IWC1 frame order or credit".into());
        }
        self.pending.push_back(PendingFrame {
            frame,
            previous,
            acknowledged: false,
            release: None,
        });
        Ok(())
    }
    #[cfg(target_os = "android")]
    pub(super) fn generation(&self) -> u64 {
        self.generation
    }
    #[cfg(target_os = "android")]
    pub(super) fn connect(pid: u32, w: u32, h: u32) -> Result<Self> {
        let expected_uid: libc::uid_t = std::env::var("IOSWINE_PRESENTER_UID")
            .map_err(|_| "set IOSWINE_PRESENTER_UID to the expected presenter UID")?
            .parse()?;
        let name = std::env::var("IOSWINE_SCANOUT_SOCKET")
            .unwrap_or_else(|_| "ioswine-scanout".to_owned());
        let pipelined =
            std::env::var_os("IOSWINE_SCANOUT_CREDITS").as_deref() == Some("2".as_ref());
        Self::connect_to(&name, expected_uid, [pid, w, h], pipelined)
    }
    fn connect_to(
        name: &str,
        expected_uid: libc::uid_t,
        offer: [u32; 3],
        pipelined: bool,
    ) -> Result<Self> {
        if pipelined {
            if let Some(peer) = Self::offer(name, expected_uid, offer, TWO_CREDITS)? {
                return Ok(peer);
            }
            eprintln!("IWC1 two credits declined, reconnecting for one credit");
        }
        Self::offer(name, expected_uid, offer, ONE_CREDIT)?
            .ok_or_else(|| "presenter declined AHB".into())
    }
    fn offer(
        name: &str,
        expected_uid: libc::uid_t,
        [pid, w, h]: [u32; 3],
        flags: u32,
    ) -> Result<Option<Self>> {
        unsafe {
            let raw = libc::socket(libc::AF_UNIX, libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC, 0);
            if raw < 0 {
                return Err(io::Error::last_os_error().into());
            }
            let fd = OwnedFd::from_raw_fd(raw);
            for opt in [libc::SO_RCVTIMEO, libc::SO_SNDTIMEO] {
                set_timeout(raw, opt, IO_TIMEOUT)?;
            }
            let mut addr: libc::sockaddr_un = mem::zeroed();
            addr.sun_family = libc::AF_UNIX as _;
            if name.is_empty() || name.len() >= addr.sun_path.len() || name.as_bytes().contains(&0)
            {
                return Err("invalid abstract scanout socket name".into());
            }
            ptr::copy_nonoverlapping(
                name.as_ptr(),
                addr.sun_path.as_mut_ptr().add(1).cast(),
                name.len(),
            );
            let addr_len =
                (mem::offset_of!(libc::sockaddr_un, sun_path) + 1 + name.len()) as libc::socklen_t;
            let start = Instant::now();
            let mut deadline = None;
            let mut adjusted = false;
            loop {
                if libc::connect(raw, (&addr as *const libc::sockaddr_un).cast(), addr_len) == 0 {
                    break;
                }
                let err = io::Error::last_os_error();
                if err.kind() == io::ErrorKind::Interrupted {
                    let deadline =
                        *deadline.get_or_insert_with(|| deadline_after(start, IO_TIMEOUT));
                    let remaining = deadline.saturating_duration_since(Instant::now());
                    if remaining.is_zero() {
                        return Err(io::Error::new(
                            io::ErrorKind::TimedOut,
                            "IWC1 connect timed out",
                        )
                        .into());
                    }
                    set_timeout(
                        raw,
                        libc::SO_SNDTIMEO,
                        remaining.max(Duration::from_micros(1)),
                    )?;
                    adjusted = true;
                    continue;
                }
                return Err(err.into());
            }
            if adjusted {
                // Keep the 2s send timeout for subsequent IWC1 sends and
                // AHardwareBuffer_sendHandleToUnixSocket on this socket.
                set_timeout(raw, libc::SO_SNDTIMEO, IO_TIMEOUT)?;
            }
            let mut cred: libc::ucred = mem::zeroed();
            let mut size = mem::size_of_val(&cred) as libc::socklen_t;
            if libc::getsockopt(
                raw,
                libc::SOL_SOCKET,
                libc::SO_PEERCRED,
                (&mut cred as *mut libc::ucred).cast(),
                &mut size,
            ) != 0
                || size as usize != mem::size_of_val(&cred)
                || cred.uid != expected_uid
                || cred.pid <= 0
            {
                return Err("unexpected scanout presenter credentials".into());
            }
            let mut b = header(1, 0, 0, 0, flags);
            words(&mut b, &[pid, w, h, 1]);
            send(&fd, &b, None)?;
            let r = receive(&fd)?;
            if r.declined(0) {
                return Ok(None);
            }
            if r.op != 0x81
                || r.generation == 0
                || r.frame != 0
                || !(r.bits == flags || r.bits == ONE_CREDIT)
                || r.released != 0
                || r.latch != 0
                || !r.fds.is_empty()
                || r.canvas.contains(&0)
            {
                return Err("presenter did not negotiate AHB".into());
            }
            let trace_latches = ["IOSWINE_CA_SCENE_TRACE", "IOSWINE_METAL_PROFILE"]
                .iter()
                .any(|key| std::env::var_os(key).as_deref() == Some("1".as_ref()));
            Ok(Some(Self {
                fd,
                generation: r.generation,
                trace_latches,
                timeline: trace_latches.then(|| super::timeline::Timeline::new(r.generation)),
                canvas: r.canvas,
                last: 0,
                credits: if r.bits == TWO_CREDITS { 2 } else { 1 },
                pending: std::collections::VecDeque::with_capacity(2),
                clock: DisplayClock::default(),
            }))
        }
    }
    pub(super) fn frame(
        &self,
        w: u32,
        h: u32,
        stride: u32,
        ready: Option<&OwnedFd>,
        frame: u64,
    ) -> Result<crate::scene_identity::CompletedFrame> {
        let crop = [0, 0, w, h];
        let destination = [0, 0, self.canvas[0], self.canvas[1]];
        let mut b = header(2, self.generation, frame, u32::from(ready.is_some()), 0);
        words(&mut b, &[w, h, 1, 1, stride, 0]);
        b.extend(u64::MAX.to_le_bytes());
        words(&mut b, &crop);
        words(&mut b, &destination);
        send(&self.fd, &b, ready)?;
        Ok(crate::scene_identity::CompletedFrame {
            generation: self.generation,
            frame,
            buffer: [w, h],
            canvas: self.canvas,
            crop,
            destination,
        })
    }
    fn validate_complete(&self, r: &Reply, released: u64) -> Result<()> {
        if r.op != 0x82
            || r.generation != self.generation
            || r.released != released
            || (r.frame != 0 && r.latch <= 0)
            || r.bits & !3 != 0
            || r.fds.len() != r.bits.count_ones() as usize
            || r.canvas != [0, 0]
            || (r.released == 0 && r.bits & 1 != 0)
        {
            return Err("invalid IWC1 completion or generation revoked".into());
        }
        Ok(())
    }
    fn receive_generation_reply(&self) -> Result<Reply> {
        let reply = receive(&self.fd)?;
        if reply.declined(self.generation) {
            return Err(io::Error::new(io::ErrorKind::UnexpectedEof, "IWC1 generation revoked").into());
        }
        Ok(reply)
    }
    fn receive_completion(&mut self) -> Result<()> {
        let reply = self.receive_generation_reply()?;
        let index = self
            .pending
            .iter()
            .position(|p| p.frame == reply.frame && !p.acknowledged)
            .ok_or("duplicate IWC1 reply or frame outside submitted window")?;
        self.validate_complete(&reply, self.pending[index].previous)?;
        self.pending[index].release = self.take_right(reply);
        self.pending[index].acknowledged = true;
        Ok(())
    }
    pub(super) fn complete(&mut self) -> Result<(u64, u64, Option<OwnedFd>)> {
        while !self
            .pending
            .front()
            .ok_or("no outstanding IWC1 submission")?
            .acknowledged
        {
            self.receive_completion()?;
        }
        let done = self.pending.pop_front().unwrap();
        self.last = done.frame;
        Ok((done.frame, done.previous, done.release))
    }
    /// Between guest requests, read actual Android replies even if the guest
    /// never paints again. An early second reply must not stall guest input
    /// waiting for the first. False means the deferred GPU poll is due.
    #[allow(dead_code)]
    pub(super) fn wait_for_guest(
        &mut self,
        guest: &std::os::unix::net::UnixStream,
        deferred_gpu: bool,
    ) -> Result<bool> {
        self.wait_for_guest_until(
            guest,
            deferred_gpu.then(|| Instant::now() + Duration::from_millis(8)),
        )
    }

    /// Wait until either the guest socket is readable (`Ok(true)`), `deadline`
    /// expires for non-blocking maintenance (`Ok(false)`), or there is neither
    /// an awaiting presenter reply nor a maintenance deadline (`Ok(true)`).
    pub(crate) fn wait_for_guest_until(
        &mut self,
        guest: &std::os::unix::net::UnixStream,
        deadline: Option<Instant>,
    ) -> Result<bool> {
        loop {
            let awaiting_reply = self.pending.iter().any(|p| !p.acknowledged);
            if !awaiting_reply && deadline.is_none() {
                return Ok(true); // the caller can block in the ordinary guest read
            }
            let timeout = deadline.map_or(-1, |t| {
                poll_timeout_ms(t.saturating_duration_since(Instant::now()))
            });
            let mut fds = [
                guest.as_raw_fd(),
                if awaiting_reply {
                    self.fd.as_raw_fd()
                } else {
                    -1
                },
            ]
            .map(|fd| libc::pollfd {
                fd,
                events: libc::POLLIN,
                revents: 0,
            });
            let rc = unsafe { libc::poll(fds.as_mut_ptr(), 2, timeout) };
            if rc < 0 {
                let err = io::Error::last_os_error();
                if err.kind() == io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(err.into());
            }
            if rc == 0 {
                if deadline.is_some_and(|t| Instant::now() < t) {
                    continue;
                }
                return Ok(false);
            }
            if fds[1].revents != 0 {
                self.receive_completion()?;
            }
            if fds[0].revents != 0 {
                return Ok(true);
            }
            if timeout == 0 {
                return Ok(false);
            }
        }
    }
    fn take_right(&mut self, r: Reply) -> Option<OwnedFd> {
        let frame = r.frame;
        let mut rights = r.fds.into_iter();
        let release = if r.bits & 1 != 0 { rights.next() } else { None };
        if frame != 0 {
            self.clock.latched(r.latch);
        }
        if self.trace_latches || frame == 1 || frame % 120 == 0 {
            eprintln!("IWC1 complete generation={} frame={frame} released={} latch_ns={} present_fence={}",self.generation,r.released,r.latch,r.bits&2!=0);
        }
        if let (Some(t), true) = (&mut self.timeline, frame != 0) {
            let present = if r.bits & 2 != 0 { rights.next() } else { None };
            let displaced = release.as_ref().and_then(|f| f.try_clone().ok());
            t.completed(frame, r.latch, present, displaced);
        }
        release
    }
    pub(super) fn drain(&mut self) -> Result<()> {
        if !self.pending.is_empty() {
            if peer_closed(&self.fd) {
                // Output::finish fences the GPU before drain. Generation loss
                // discards these slots; they must never become reusable credits.
                self.pending.clear();
                self.last = 0;
                return Ok(());
            }
            return Err("IWC1 drain with outstanding frames".into());
        }
        if self.last != 0 {
            let r = match send(&self.fd, &header(3, self.generation, 0, 0, 0), None)
                .and_then(|()| self.receive_generation_reply())
            {
                Ok(r) => r,
                Err(e) if crate::peer_revoked(e.as_ref()) => {
                    self.last = 0;
                    return Ok(());
                }
                Err(e) => return Err(e),
            };
            if r.frame != 0 {
                return Err("unexpected IWC1 drain receipt".into());
            }
            self.validate_complete(&r, self.last)?;
            drop(self.take_right(r));
            if let Some(t) = &mut self.timeline {
                t.finish();
            }
            self.last = 0;
        }
        Ok(())
    }
}
#[cfg(target_os = "android")]
impl AsRawFd for Peer {
    fn as_raw_fd(&self) -> i32 {
        self.fd.as_raw_fd()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn display_clock_follows_latch_cadence() {
        // 120 Hz panel, latches every one or two refreshes with +-0.4 ms jitter.
        let p = 8_333_333i64;
        let mut c = DisplayClock::default();
        let mut t = 1_000_000_000_000i64;
        for i in 0..40 {
            t += p * (1 + (i % 3 == 0) as i64);
            c.latched(t + [0, 400_000, -300_000, 150_000][i % 4]);
        }
        assert!((c.period_ns - p).abs() < 100_000, "period {}", c.period_ns);
        assert!((c.latch_ns - t).abs() <= 400_000);
        // A 60 Hz producer that never hits consecutive refreshes yields a
        // 16.7 ms grid: still a valid cadence for a 60 Hz guest.
        let mut c = DisplayClock::default();
        for i in 1..20 {
            c.latched(i * 2 * p);
        }
        assert!((c.period_ns - 2 * p).abs() < 10);
        // Idle gaps, a stale or zero latch and out-of-range deltas are ignored.
        let before = c.period_ns;
        c.latched(0);
        c.latched(c.latch_ns - p);
        c.latched(c.latch_ns + 5_000_000_000);
        assert_eq!(c.period_ns, before);
        assert_eq!(DisplayClock::default().period_ns, 0);
    }
    fn reply(generation: u64, frame: u64, released: u64, bits: u32) -> Vec<u8> {
        let mut b = header(0x82, generation, frame, bits.count_ones(), bits);
        b.extend(released.to_le_bytes());
        words(&mut b, &[0, 0]);
        b.extend(42i64.to_le_bytes());
        b
    }
    #[test]
    fn drain_after_revoke_is_idempotent() -> Result<()> {
        let (mut peer, receiver) = headless_peer()?;
        peer.sent(1)?;
        send(&receiver, &reply(1, 1, 0, 0), None)?;
        peer.complete()?;
        drop(receiver);
        peer.drain()?;
        assert_eq!(peer.last, 0);
        peer.drain()
    }
    #[test]
    fn drain_preserves_live_outstanding_credit() -> Result<()> {
        let (mut peer, receiver) = headless_peer()?;
        peer.sent(1)?;
        assert!(peer.drain().is_err());
        assert_eq!(peer.outstanding(), 1);
        drop(receiver);
        peer.drain()?;
        assert_eq!(peer.outstanding(), 0);
        Ok(())
    }
    #[test]
    fn drain_distinguishes_eof_from_malformed_peer_reply() -> Result<()> {
        for close in [false, true] {
            let (mut peer, receiver) = headless_peer()?;
            peer.last = 7;
            let presenter = std::thread::spawn(move || {
                record::<32>(&receiver).unwrap();
                if !close {
                    send(&receiver, &[0], None).unwrap();
                }
            });
            assert_eq!(peer.drain().is_ok(), close);
            assert_eq!(peer.last, if close { 0 } else { 7 });
            presenter.join().unwrap();
        }
        Ok(())
    }
    #[test]
    fn single_submission_receives_complete_while_guest_is_idle() -> Result<()> {
        use std::{os::unix::net::UnixStream, sync::mpsc};
        let (mut peer, receiver) = headless_peer()?;
        let (guest, idle_client) = UnixStream::pair()?;
        peer.frame(64, 64, 64, None, 1)?;
        peer.sent(1)?;
        let _frame = record::<96>(&receiver)?;
        send(&receiver, &reply(1, 1, 0, 0), None)?;
        // Reproduce the old guest-only read: only the IWC1 socket is ready.
        let mut fds = [guest.as_raw_fd(), peer.fd.as_raw_fd()].map(|fd| libc::pollfd {
            fd,
            events: libc::POLLIN,
            revents: 0,
        });
        assert_eq!(unsafe { libc::poll(fds.as_mut_ptr(), 2, 0) }, 1);
        assert_eq!((fds[0].revents, fds[1].revents), (0, libc::POLLIN));
        let (sender, received) = mpsc::channel();
        let helper = std::thread::spawn(move || {
            assert!(peer.wait_for_guest(&guest, false).unwrap());
            sender.send(peer).unwrap();
        });
        // No second FRAME, DRAIN, or guest request. Closing the guest only
        // after the timeout bounds this test even if it regresses to waiting
        // for guest traffic before reading the presenter's packet.
        let result = received.recv_timeout(Duration::from_secs(2));
        drop(idle_client);
        helper.join().unwrap();
        let mut peer = result?;
        assert!(peer.pending[0].acknowledged);
        assert_eq!(peer.outstanding(), 1);
        assert!(peer.sent(2).is_err()); // caching the ACK did not recycle the slot
        let (frame, released, fence) = peer.complete()?;
        assert_eq!((frame, released), (1, 0));
        assert!(fence.is_none());
        Ok(())
    }
    #[test]
    fn idle_reordered_reply_does_not_block_guest_or_retire_its_predecessor() -> Result<()> {
        use std::{io::Write, os::unix::net::UnixStream};
        let (mut p, receiver) = headless_peer()?;
        let (guest, mut client) = UnixStream::pair()?;
        set_timeout(p.fd.as_raw_fd(), libc::SO_RCVTIMEO, Duration::from_secs(1))?;
        p.credits = 2;
        p.sent(1)?;
        p.sent(2)?;
        // The GPU flush deadline stays live independently of IWC1 callbacks.
        assert!(!p.wait_for_guest(&guest, true)?);
        send(&receiver, &reply(1, 2, 1, 0), None)?;
        client.write_all(b"g")?;
        assert!(p.wait_for_guest(&guest, false)?);
        assert!(!p.pending[0].acknowledged && p.pending[1].acknowledged);
        assert_eq!(p.outstanding(), 2);
        send(&receiver, &reply(1, 1, 0, 0), None)?;
        assert_eq!(p.complete()?.0, 1);
        assert_eq!(p.complete()?.1, 1);
        Ok(())
    }
    #[test]
    fn displaced_frame_owns_the_release_right() -> Result<()> {
        let (mut p, other) = headless_peer()?;
        let event = unsafe { libc::eventfd(9, libc::EFD_CLOEXEC) };
        assert!(event >= 0);
        let event = unsafe { OwnedFd::from_raw_fd(event) };
        p.frame(13, 9, 16, Some(&event), 1)?;
        let (bytes, acquire) = record::<96>(&other)?;
        let mut c = crate::Cursor(&bytes);
        assert_eq!(
            (c.u()?, c.u()?, u64word(&mut c)?, u64word(&mut c)?),
            (MAGIC, 2, 1, 1)
        );
        assert_eq!(c.u()?, 1);
        assert_eq!(acquire.len(), 1);
        assert_eq!(
            &bytes[32..56],
            &[13u32, 9, 1, 1, 16, 0].map(u32::to_le_bytes).concat()
        );
        send(&other, &reply(1, 1, 0, 0), None)?;
        p.sent(1)?;
        assert_eq!(p.complete()?.1, 0);
        send(&other, &reply(1, 2, 1, 1), Some(&event))?;
        p.sent(2)?;
        let (_, id, fence) = p.complete()?;
        assert_eq!(id, 1);
        let fence = fence.unwrap();
        let mut value = 0u64;
        assert_eq!(
            unsafe { libc::read(fence.as_raw_fd(), (&mut value as *mut u64).cast(), 8) },
            8
        );
        assert_eq!(value, 9);
        send(&other, &reply(1, 0, 2, 0), None)?;
        p.drain()?;
        let (drain, _) = record::<32>(&other)?;
        assert_eq!(drain.as_slice(), header(3, 1, 0, 0, 0));
        Ok(())
    }
    #[test]
    fn stale_generation_and_premature_release_rejected() -> Result<()> {
        let (mut p, other) = headless_peer()?;
        let (guest, _client) = std::os::unix::net::UnixStream::pair()?;
        p.sent(1)?;
        for b in [reply(2, 1, 0, 0), reply(1, 1, 1, 0), reply(1, 1, 0, 1)] {
            send(&other, &b, None)?;
            assert!(p.wait_for_guest(&guest, false).is_err());
            assert!(!p.pending[0].acknowledged);
            send(&other, &b, None)?;
            assert!(p.complete().is_err());
        }
        Ok(())
    }

    #[test]
    fn retire_recognizes_only_current_decline_or_eof() -> Result<()> {
        let (mut peer, remote) = headless_peer()?;
        peer.sent(1)?;
        let decline = |generation, frame| {
            let mut packet = header(IWSC_DECLINED, generation, frame, 0, 0);
            packet.resize(56, 0);
            packet
        };
        // A zero-byte read without HUP reproduces the EOF classification race.
        for (packet, revoked) in [
            (decline(2, 0), false),
            (decline(1, 1), false),
            (vec![0], false),
            (decline(1, 0), true),
            (vec![], true),
        ] {
            send(&remote, &packet, None)?;
            let err = peer.complete().unwrap_err();
            assert_eq!(crate::peer_revoked(err.as_ref()), revoked);
            assert_eq!(peer.outstanding(), 1);
        }
        Ok(())
    }

    fn ready(bits: u32) -> Vec<u8> {
        let mut b = header(0x81, 1234, 0, 0, bits);
        b.extend(0u64.to_le_bytes());
        words(&mut b, &[640, 480]);
        b.extend(0i64.to_le_bytes());
        b
    }
    #[test]
    fn negotiates_capacity_or_reconnects_only_after_explicit_decline() -> Result<()> {
        use std::sync::atomic::{AtomicU32, Ordering};
        static SERIAL: AtomicU32 = AtomicU32::new(0);
        for (requested, decline, accepted) in [
            (false, false, 1),
            (true, false, 2),
            (true, false, 1),
            (true, true, 1),
        ] {
            let name = format!(
                "ioswine-credit-test-{}-{}",
                std::process::id(),
                SERIAL.fetch_add(1, Ordering::Relaxed)
            );
            let listener = unsafe {
                let raw = libc::socket(libc::AF_UNIX, libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC, 0);
                assert!(raw >= 0);
                let listener = OwnedFd::from_raw_fd(raw);
                let mut addr: libc::sockaddr_un = mem::zeroed();
                addr.sun_family = libc::AF_UNIX as _;
                ptr::copy_nonoverlapping(
                    name.as_ptr(),
                    addr.sun_path.as_mut_ptr().add(1).cast(),
                    name.len(),
                );
                assert_eq!(
                    libc::bind(
                        raw,
                        (&addr as *const libc::sockaddr_un).cast(),
                        (mem::offset_of!(libc::sockaddr_un, sun_path) + 1 + name.len()) as _
                    ),
                    0
                );
                assert_eq!(libc::listen(raw, 2), 0);
                listener
            };
            let server = std::thread::spawn(move || {
                for attempt in 0..=usize::from(decline) {
                    let raw = unsafe {
                        libc::accept4(
                            listener.as_raw_fd(),
                            ptr::null_mut(),
                            ptr::null_mut(),
                            libc::SOCK_CLOEXEC,
                        )
                    };
                    assert!(raw >= 0);
                    let conn = unsafe { OwnedFd::from_raw_fd(raw) };
                    let flags = if requested && attempt == 0 {
                        TWO_CREDITS
                    } else {
                        ONE_CREDIT
                    };
                    let (actual, rights) = record::<48>(&conn).unwrap();
                    let mut expected = header(1, 0, 0, 0, flags);
                    words(&mut expected, &[77, 640, 480, 1]);
                    assert!(rights.is_empty());
                    assert_eq!(&actual[..], expected);
                    if decline && attempt == 0 {
                        let mut b = header(0x83, 0, 0, 0, 0);
                        b.resize(56, 0);
                        send(&conn, &b, None).unwrap();
                    } else {
                        let agreed = if accepted == 2 {
                            TWO_CREDITS
                        } else {
                            ONE_CREDIT
                        };
                        send(&conn, &ready(agreed), None).unwrap();
                    }
                    drop(conn);
                }
            });
            let peer =
                Peer::connect_to(&name, unsafe { libc::geteuid() }, [77, 640, 480], requested)?;
            assert_eq!(peer.credits(), accepted);
            assert_eq!(peer.outstanding(), 0);
            server.join().unwrap();
        }
        Ok(())
    }
    #[test]
    fn reverse_callbacks_keep_the_correct_release_fences_and_drain_last() -> Result<()> {
        let (mut p, receiver) = headless_peer()?;
        p.credits = 2;
        // Non-consecutive IDs. The callback for 8 arrives first, carrying
        // the release for 5. It cannot be consumed as ACK(5).
        p.sent(5)?;
        p.sent(8)?;
        assert!(p.sent(11).is_err());
        assert!(p.drain().is_err());
        let event = unsafe { libc::eventfd(17, libc::EFD_CLOEXEC) };
        assert!(event >= 0);
        let fence = unsafe { OwnedFd::from_raw_fd(event) };
        send(&receiver, &reply(1, 8, 5, 1), Some(&fence))?;
        send(&receiver, &reply(1, 5, 0, 0), None)?;
        let (frame, released, fd) = p.complete()?;
        assert_eq!(frame, 5);
        assert_eq!(released, 0);
        assert!(fd.is_none());
        p.sent(11)?;
        let (frame, released, fd) = p.complete()?;
        assert_eq!((frame, released), (8, 5));
        let mut count = 0u64;
        assert_eq!(
            unsafe { libc::read(fd.unwrap().as_raw_fd(), (&mut count as *mut u64).cast(), 8) },
            8
        );
        assert_eq!(count, 17);
        send(&receiver, &reply(1, 11, 8, 0), None)?;
        assert_eq!(p.complete()?.1, 8);
        send(&receiver, &reply(1, 0, 11, 0), None)?;
        p.drain()?;
        Ok(())
    }
    #[test]
    fn second_credit_never_accepts_unsent_duplicate_or_misassigned_replies() -> Result<()> {
        for packets in [
            vec![reply(1, 3, 2, 0)],
            vec![reply(1, 2, 0, 0)],
            vec![reply(1, 2, 1, 0), reply(1, 2, 1, 0)],
            vec![reply(1, 2, 1, 0), reply(9, 1, 0, 0)],
        ] {
            let (mut p, r) = headless_peer()?;
            p.credits = 2;
            p.sent(1)?;
            p.sent(2)?;
            for packet in packets {
                send(&r, &packet, None)?;
            }
            drop(r);
            assert!(p.complete().is_err());
            assert_eq!(p.outstanding(), 2);
        }
        // Losing the peer leaves the first frame's release uncertain even if
        // an early second callback had been received. No stale credit escapes.
        let (mut p, r) = headless_peer()?;
        p.credits = 2;
        p.sent(1)?;
        p.sent(2)?;
        send(&r, &reply(1, 2, 1, 0), None)?;
        drop(r);
        assert!(p.complete().is_err());
        Ok(())
    }

    use std::sync::{
        atomic::{AtomicBool, AtomicUsize, Ordering},
        Arc, Mutex, MutexGuard,
    };

    static SIGUSR1_LOCK: Mutex<()> = Mutex::new(());
    static SIGUSR1_HITS: AtomicUsize = AtomicUsize::new(0);

    extern "C" fn handle_sigusr1(_: libc::c_int) {
        SIGUSR1_HITS.fetch_add(1, Ordering::Relaxed);
    }

    struct Sigusr1Guard {
        _lock: MutexGuard<'static, ()>,
        prev: libc::sigaction,
    }
    impl Sigusr1Guard {
        fn install() -> Self {
            let lock = SIGUSR1_LOCK.lock().unwrap_or_else(|e| e.into_inner());
            SIGUSR1_HITS.store(0, Ordering::Relaxed);
            unsafe {
                let mut sa: libc::sigaction = mem::zeroed();
                sa.sa_sigaction = handle_sigusr1 as *const () as libc::sighandler_t;
                // Deliberately omit SA_RESTART so blocking syscalls return EINTR.
                sa.sa_flags = 0;
                libc::sigemptyset(&mut sa.sa_mask);
                let mut prev: libc::sigaction = mem::zeroed();
                assert_eq!(libc::sigaction(libc::SIGUSR1, &sa, &mut prev), 0);
                Self { _lock: lock, prev }
            }
        }
        fn hits(&self) -> usize {
            SIGUSR1_HITS.load(Ordering::Relaxed)
        }
    }
    impl Drop for Sigusr1Guard {
        fn drop(&mut self) {
            unsafe {
                assert_eq!(
                    libc::sigaction(libc::SIGUSR1, &self.prev, ptr::null_mut()),
                    0
                );
            }
        }
    }

    struct SignalStorm {
        stop: Arc<AtomicBool>,
        thread: Option<std::thread::JoinHandle<()>>,
    }
    impl SignalStorm {
        fn start(interval: Duration) -> Self {
            let target = unsafe { libc::pthread_self() };
            let stop = Arc::new(AtomicBool::new(false));
            let flag = Arc::clone(&stop);
            let ready = Arc::new(std::sync::Barrier::new(2));
            let ready_child = Arc::clone(&ready);
            let thread = std::thread::spawn(move || {
                ready_child.wait();
                while !flag.load(Ordering::Acquire) {
                    unsafe {
                        let _ = libc::pthread_kill(target, libc::SIGUSR1);
                    }
                    std::thread::sleep(interval);
                }
            });
            ready.wait();
            Self {
                stop,
                thread: Some(thread),
            }
        }
    }
    impl Drop for SignalStorm {
        fn drop(&mut self) {
            self.stop.store(true, Ordering::Release);
            if let Some(thread) = self.thread.take() {
                let _ = thread.join();
            }
            // Flush any queued SIGUSR1 on this thread before Sigusr1Guard restores disposition.
            unsafe {
                libc::sched_yield();
            }
        }
    }

    fn fill_seqpacket_send_buffer(fd: &OwnedFd) -> usize {
        unsafe {
            let small: libc::c_int = 4096;
            assert_eq!(
                libc::setsockopt(
                    fd.as_raw_fd(),
                    libc::SOL_SOCKET,
                    libc::SO_SNDBUF,
                    (&small as *const libc::c_int).cast(),
                    mem::size_of_val(&small) as _,
                ),
                0
            );
        }
        let mut filled = 0usize;
        for chunk in [&[0xAAu8; 1024][..], &[0x55u8; 96][..]] {
            let mut hit_full = false;
            for _ in 0..4096 {
                let n = unsafe {
                    libc::send(
                        fd.as_raw_fd(),
                        chunk.as_ptr().cast(),
                        chunk.len(),
                        libc::MSG_DONTWAIT | libc::MSG_NOSIGNAL,
                    )
                };
                if n == chunk.len() as isize {
                    filled += 1;
                    continue;
                }
                assert!(n < 0);
                let err = io::Error::last_os_error();
                assert_eq!(err.kind(), io::ErrorKind::WouldBlock);
                hit_full = true;
                break;
            }
            assert!(hit_full, "seqpacket send buffer did not saturate");
        }
        assert!(filled > 0);
        filled
    }

    #[test]
    fn iwc1_recvmsg_and_sendmsg_survive_eintr() -> Result<()> {
        let sig = Sigusr1Guard::install();

        // 1. recvmsg (Peer::complete + Peer::drain + SCM_RIGHTS) under SIGUSR1 storm.
        let (mut p, other) = headless_peer()?;
        set_timeout(p.fd.as_raw_fd(), libc::SO_RCVTIMEO, IO_TIMEOUT)?;
        let peer_thread = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(60));
            send(&other, &reply(1, 1, 0, 0), None).unwrap();
            std::thread::sleep(Duration::from_millis(60));
            let event = unsafe { libc::eventfd(19, libc::EFD_CLOEXEC) };
            assert!(event >= 0);
            let fence = unsafe { OwnedFd::from_raw_fd(event) };
            send(&other, &reply(1, 2, 1, 1), Some(&fence)).unwrap();
            let (drain, _) = record::<32>(&other).unwrap();
            assert_eq!(drain.as_slice(), header(3, 1, 0, 0, 0));
            std::thread::sleep(Duration::from_millis(40));
            send(&other, &reply(1, 0, 2, 0), None).unwrap();
        });
        {
            let _storm = SignalStorm::start(Duration::from_millis(2));
            p.sent(1)?;
            assert_eq!(p.complete()?.1, 0);
            p.sent(2)?;
            let (frame, released, fence) = p.complete()?;
            assert_eq!((frame, released), (2, 1));
            let mut value = 0u64;
            assert_eq!(
                unsafe {
                    libc::read(
                        fence.unwrap().as_raw_fd(),
                        (&mut value as *mut u64).cast(),
                        8,
                    )
                },
                8
            );
            assert_eq!(value, 19);
            p.drain()?;
        }
        peer_thread.join().unwrap();
        assert!(
            sig.hits() >= 5,
            "expected SIGUSR1 hits during recvmsg, got {}",
            sig.hits()
        );

        // 2. sendmsg (Peer::frame + SCM_RIGHTS) blocked on full send buffer under SIGUSR1 storm.
        SIGUSR1_HITS.store(0, Ordering::Relaxed);
        let (p, other) = headless_peer()?;
        set_timeout(p.fd.as_raw_fd(), libc::SO_SNDTIMEO, IO_TIMEOUT)?;
        let filled = fill_seqpacket_send_buffer(&p.fd);
        let event = unsafe { libc::eventfd(23, libc::EFD_CLOEXEC) };
        assert!(event >= 0);
        let acquire = unsafe { OwnedFd::from_raw_fd(event) };
        let drainer = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(60));
            let mut scratch = [0u8; 1024];
            for _ in 0..filled {
                let n = unsafe {
                    libc::recv(
                        other.as_raw_fd(),
                        scratch.as_mut_ptr().cast(),
                        scratch.len(),
                        0,
                    )
                };
                assert!(n > 0);
            }
            let (bytes, fds) = record::<96>(&other).unwrap();
            let mut c = crate::Cursor(&bytes);
            assert_eq!(
                (
                    c.u().unwrap(),
                    c.u().unwrap(),
                    u64word(&mut c).unwrap(),
                    u64word(&mut c).unwrap()
                ),
                (MAGIC, 2, 1, 1)
            );
            assert_eq!(fds.len(), 1);
            let mut val = 0u64;
            assert_eq!(
                unsafe { libc::read(fds[0].as_raw_fd(), (&mut val as *mut u64).cast(), 8) },
                8
            );
            assert_eq!(val, 23);
        });
        {
            let _storm = SignalStorm::start(Duration::from_millis(2));
            p.frame(13, 9, 16, Some(&acquire), 1)?;
        }
        drainer.join().unwrap();
        assert!(
            sig.hits() >= 5,
            "expected SIGUSR1 hits during sendmsg, got {}",
            sig.hits()
        );
        Ok(())
    }

    #[test]
    fn connect_survives_eintr() -> Result<()> {
        let sig = Sigusr1Guard::install();
        let name = format!("ioswine-connect-eintr-{}", std::process::id());
        let mut addr: libc::sockaddr_un = unsafe { mem::zeroed() };
        addr.sun_family = libc::AF_UNIX as _;
        unsafe {
            ptr::copy_nonoverlapping(
                name.as_ptr(),
                addr.sun_path.as_mut_ptr().add(1).cast(),
                name.len(),
            );
        }
        let addr_len =
            (mem::offset_of!(libc::sockaddr_un, sun_path) + 1 + name.len()) as libc::socklen_t;
        let listener = unsafe {
            let raw = libc::socket(libc::AF_UNIX, libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC, 0);
            assert!(raw >= 0);
            let listener = OwnedFd::from_raw_fd(raw);
            assert_eq!(
                libc::bind(raw, (&addr as *const libc::sockaddr_un).cast(), addr_len),
                0
            );
            assert_eq!(libc::listen(raw, 1), 0);
            listener
        };
        let mut backlog = Vec::new();
        let mut hit_full = false;
        for _ in 0..64 {
            let raw = unsafe {
                libc::socket(
                    libc::AF_UNIX,
                    libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC | libc::SOCK_NONBLOCK,
                    0,
                )
            };
            assert!(raw >= 0);
            let fd = unsafe { OwnedFd::from_raw_fd(raw) };
            let rc =
                unsafe { libc::connect(raw, (&addr as *const libc::sockaddr_un).cast(), addr_len) };
            if rc == 0 {
                backlog.push(fd);
                continue;
            }
            let err = io::Error::last_os_error();
            assert!(
                err.kind() == io::ErrorKind::WouldBlock
                    || err.raw_os_error() == Some(libc::EINPROGRESS),
                "unexpected backlog fill error: {err}"
            );
            hit_full = true;
            break;
        }
        assert!(hit_full && !backlog.is_empty());
        let drain_count = backlog.len();
        let server = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(60));
            for _ in 0..drain_count {
                let raw = unsafe {
                    libc::accept4(
                        listener.as_raw_fd(),
                        ptr::null_mut(),
                        ptr::null_mut(),
                        libc::SOCK_CLOEXEC,
                    )
                };
                assert!(raw >= 0);
                drop(unsafe { OwnedFd::from_raw_fd(raw) });
            }
            let raw = unsafe {
                libc::accept4(
                    listener.as_raw_fd(),
                    ptr::null_mut(),
                    ptr::null_mut(),
                    libc::SOCK_CLOEXEC,
                )
            };
            assert!(raw >= 0);
            let conn = unsafe { OwnedFd::from_raw_fd(raw) };
            let (actual, rights) = record::<48>(&conn).unwrap();
            let mut expected = header(1, 0, 0, 0, TWO_CREDITS);
            words(&mut expected, &[77, 640, 480, 1]);
            assert!(rights.is_empty());
            assert_eq!(&actual[..], expected);
            send(&conn, &ready(TWO_CREDITS), None).unwrap();
        });
        let peer = {
            let _storm = SignalStorm::start(Duration::from_millis(2));
            Peer::connect_to(&name, unsafe { libc::geteuid() }, [77, 640, 480], true)?
        };
        server.join().unwrap();
        drop(backlog);
        assert_eq!(peer.credits(), 2);
        assert_eq!(socket_timeout(&peer.fd, libc::SO_SNDTIMEO), IO_TIMEOUT);
        assert!(
            sig.hits() >= 5,
            "expected SIGUSR1 hits during connect, got {}",
            sig.hits()
        );
        Ok(())
    }

    #[test]
    fn wait_fd_survives_eintr_and_respects_deadline() -> Result<()> {
        let sig = Sigusr1Guard::install();

        // 1. Signaled while bombarded by SIGUSR1 -> completes cleanly.
        let raw = unsafe { libc::eventfd(0, libc::EFD_CLOEXEC) };
        assert!(raw >= 0);
        let event = unsafe { OwnedFd::from_raw_fd(raw) };
        let dup_raw = unsafe { libc::fcntl(event.as_raw_fd(), libc::F_DUPFD_CLOEXEC, 0) };
        assert!(dup_raw >= 0);
        let writer_fd = unsafe { OwnedFd::from_raw_fd(dup_raw) };
        let signaler = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(60));
            let one = 1u64;
            assert_eq!(
                unsafe { libc::write(writer_fd.as_raw_fd(), (&one as *const u64).cast(), 8) },
                8
            );
        });
        {
            let _storm = SignalStorm::start(Duration::from_millis(2));
            wait_fd(&event, Duration::from_secs(2))?;
        }
        signaler.join().unwrap();
        assert!(
            sig.hits() >= 5,
            "expected SIGUSR1 hits during wait_fd, got {}",
            sig.hits()
        );

        // 2. Never signaled under continuous SIGUSR1 storm -> fails within its deadline.
        SIGUSR1_HITS.store(0, Ordering::Relaxed);
        let raw = unsafe { libc::eventfd(0, libc::EFD_CLOEXEC) };
        assert!(raw >= 0);
        let unsignaled = unsafe { OwnedFd::from_raw_fd(raw) };
        let (res, elapsed) = {
            let _storm = SignalStorm::start(Duration::from_millis(3));
            let t0 = Instant::now();
            let res = wait_fd(&unsignaled, Duration::from_millis(120));
            (res, t0.elapsed())
        };
        assert!(res.is_err());
        assert!(
            elapsed >= Duration::from_millis(100),
            "wait_fd failed prematurely on EINTR: {elapsed:?}"
        );
        assert!(
            elapsed < Duration::from_millis(600),
            "wait_fd extended deadline across EINTR: {elapsed:?}"
        );
        assert!(
            sig.hits() >= 5,
            "expected SIGUSR1 hits during wait_fd timeout, got {}",
            sig.hits()
        );
        Ok(())
    }

    #[test]
    fn iwc1_timeouts_stay_bounded_under_eintr() -> Result<()> {
        let sig = Sigusr1Guard::install();

        // 1. recvmsg timeout stays bounded under continuous SIGUSR1 storm.
        let (mut p, _other) = headless_peer()?;
        set_timeout(
            p.fd.as_raw_fd(),
            libc::SO_RCVTIMEO,
            Duration::from_millis(120),
        )?;
        p.sent(1)?;
        let (res, elapsed) = {
            let _storm = SignalStorm::start(Duration::from_millis(3));
            let t0 = Instant::now();
            let res = p.complete();
            (res, t0.elapsed())
        };
        assert!(res.is_err());
        assert!(
            elapsed >= Duration::from_millis(100),
            "recvmsg failed prematurely on EINTR: {elapsed:?}"
        );
        assert!(
            elapsed < Duration::from_millis(600),
            "recvmsg extended deadline across EINTR: {elapsed:?}"
        );
        assert!(
            sig.hits() >= 5,
            "expected SIGUSR1 hits during recvmsg timeout, got {}",
            sig.hits()
        );

        // 2. sendmsg timeout stays bounded under continuous SIGUSR1 storm.
        SIGUSR1_HITS.store(0, Ordering::Relaxed);
        let (p, _other) = headless_peer()?;
        set_timeout(
            p.fd.as_raw_fd(),
            libc::SO_SNDTIMEO,
            Duration::from_millis(120),
        )?;
        let _ = fill_seqpacket_send_buffer(&p.fd);
        let (res, elapsed) = {
            let _storm = SignalStorm::start(Duration::from_millis(3));
            let t0 = Instant::now();
            let res = p.frame(13, 9, 16, None, 1);
            (res, t0.elapsed())
        };
        assert!(res.is_err());
        assert!(
            elapsed >= Duration::from_millis(100),
            "sendmsg failed prematurely on EINTR: {elapsed:?}"
        );
        assert!(
            elapsed < Duration::from_millis(600),
            "sendmsg extended deadline across EINTR: {elapsed:?}"
        );
        assert!(
            sig.hits() >= 5,
            "expected SIGUSR1 hits during sendmsg timeout, got {}",
            sig.hits()
        );
        Ok(())
    }

    #[test]
    fn wait_for_guest_until_prefers_ready_guest_and_wakes_early_on_quiet_deadline() -> Result<()> {
        use std::{io::Write, os::unix::net::UnixStream};
        let (mut p, receiver) = headless_peer()?;
        let (guest, mut client) = UnixStream::pair()?;
        p.credits = 2;
        p.sent(1)?;

        // Expired deadline with idle guest returns Ok(false) immediately (non-blocking).
        let t0 = Instant::now();
        assert!(!p.wait_for_guest_until(&guest, Some(t0))?);
        assert!(t0.elapsed() < Duration::from_millis(50));

        // Expired deadline with ready guest prioritizes the guest request.
        client.write_all(b"x")?;
        assert!(p.wait_for_guest_until(&guest, Some(Instant::now()))?);
        let mut drain = [0u8; 1];
        std::io::Read::read_exact(&mut (&guest), &mut drain)?;

        // Presenter reply arrives during a long quiet deadline, then guest wakes early.
        send(&receiver, &reply(1, 1, 0, 0), None)?;
        let quiet_deadline = Instant::now() + Duration::from_millis(500);
        let waker = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(20));
            client.write_all(b"y").unwrap();
        });
        let start = Instant::now();
        assert!(p.wait_for_guest_until(&guest, Some(quiet_deadline))?);
        let elapsed = start.elapsed();
        waker.join().unwrap();
        assert!(p.pending[0].acknowledged);
        assert!(
            elapsed < Duration::from_millis(250),
            "guest waited behind quiet deadline: {elapsed:?}"
        );
        Ok(())
    }
}
