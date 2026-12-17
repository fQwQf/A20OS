#![no_std]

//! The UDP and raw send transactions: the datagram ceiling, the lazy bind, the
//! destination resolution, the local-delivery choice and the stack path.
//!
//! The C side keeps the primitives this module calls: the socket lock and pair,
//! the reference and free, the pbuf alloc/fill/free, the address conversion, the
//! IP-option snapshot and its reapply, the lane lock and the per-protocol shared
//! lock, the lwIP send calls, the receive-queue enqueue (immediate and blocking),
//! the wakeup, the namespace tests and the allocator.
//!
//! Everything that is a *decision* is here: refusing a datagram over the socket's
//! send ceiling before anything is allocated, the lazy bind (a v6 loopback
//! address versus the v4 any-address udp_bind with its lane store), resolving the
//! destination from the connected peer or the table and dropping a stale
//! back-pointer, the namespace refusal, delivering to a local socket through a
//! blocking or immediate enqueue, and the stack path's ordering and status
//! mapping.

use core::ffi::c_void;
use core::mem::MaybeUninit;
use core::ptr;

const AF_INET6: i32 = 10;
const MSG_DONTWAIT: i32 = 0x40;

const ENOMEM: i32 = 12;
const EIO: i32 = 5;
const EMSGSIZE: i32 = 90;
const ENOTSOCK: i32 = 88;
const EDESTADDRREQ: i32 = 89;
const ECONNREFUSED: i32 = 111;

const SHARED_UDP: i32 = 0;
const SHARED_RAW: i32 = 1;

/// `ip_addr_t`, opaque here: C fills it and hands it to the send call.
#[repr(C, align(8))]
struct IpBuf([u8; 32]);

impl IpBuf {
    fn new() -> IpBuf {
        IpBuf([0u8; 32])
    }

    fn as_mut_ptr(&mut self) -> *mut c_void {
        self.0.as_mut_ptr() as *mut c_void
    }
}

/// `net_inet_ip_options_snapshot_t`, opaque here: taken and reapplied by C.
#[repr(C, align(8))]
struct OptsBuf([u8; 32]);

impl OptsBuf {
    fn new() -> OptsBuf {
        OptsBuf([0u8; 32])
    }

    fn as_mut_ptr(&mut self) -> *mut c_void {
        self.0.as_mut_ptr() as *mut c_void
    }
}

#[repr(C)]
pub struct SendView {
    pub s: *mut c_void,
    pub net_ns: *mut *mut c_void,
    pub domain: *mut i32,
    pub bound: *mut i32,
    pub connected: *mut i32,
    pub nonblock: *mut i32,
    pub send_timeout_ticks: *mut u64,
    pub rx_count: *mut i32,
    pub local: *mut u8,
    pub local_len: *mut usize,
    pub peer_addr: *mut u8,
    pub peer_len: *mut usize,
    pub peer: *mut *mut c_void,
    pub udp: *mut *mut c_void,
    pub raw: *mut *mut c_void,
}

#[repr(C)]
pub struct SendPair {
    pub lo: *mut c_void,
    pub hi: *mut c_void,
    pub flags: u64,
}

impl SendPair {
    fn zero() -> SendPair {
        SendPair { lo: ptr::null_mut(), hi: ptr::null_mut(), flags: 0 }
    }
}

unsafe extern "C" {
    fn a20_net_inet_send_udp_control_packet(
        pcb: *mut c_void, p: *mut c_void, dest: *const c_void,
        port: u16, ifindex: u32, source: u32,
    ) -> i32;
    fn a20_net_inet_send_view_init(s: *mut c_void, out: *mut SendView);
    fn a20_net_inet_send_lock(s: *mut c_void, flags: *mut u64);
    fn a20_net_inet_send_unlock(s: *mut c_void, flags: u64);
    fn a20_net_inet_send_lock2(a: *mut c_void, b: *mut c_void,
                               pair: *mut SendPair);
    fn a20_net_inet_send_unlock2(pair: *mut SendPair);
    fn a20_net_inet_send_is_live(s: *mut c_void) -> i32;
    fn a20_net_inet_send_ref(s: *mut c_void);
    fn a20_net_inet_send_free(s: *mut c_void);
    fn a20_net_inet_send_buf_in_force(s: *mut c_void) -> u32;
    fn a20_net_inet_send_ephemeral_port() -> u16;
    fn a20_net_inet_send_bind_v6(s: *mut c_void, port: u16) -> i32;
    fn a20_net_inet_send_bind_v4(s: *mut c_void, port: u16) -> i32;
    fn a20_net_inet_send_find_udp_dst(s: *mut c_void, addr: *const c_void,
                                      len: usize) -> *mut c_void;
    fn a20_net_inet_send_namespace_target(s: *mut c_void, addr: *const c_void,
                                          len: usize) -> i32;
    fn a20_net_inet_send_ns_initial(s: *mut c_void) -> i32;
    fn a20_net_inet_send_enqueue_locked(dst: *mut c_void, buf: *const c_void,
                                        len: usize, src_local: *const u8,
                                        src_len: usize) -> i32;
    fn a20_net_inet_send_enqueue_blocking(s: *mut c_void, dst: *mut c_void,
                                          buf: *const c_void, len: usize,
                                          src_local: *const u8, src_len: usize,
                                          dontwait: i32, timeout: u64) -> i32;
    fn a20_net_inet_send_collect_read(dst: *mut c_void, wake_q: *mut c_void);
    fn a20_net_inet_send_wakeq_init(wake_q: *mut c_void);
    fn a20_net_inet_send_wakeq_flush(wake_q: *mut c_void);
    fn a20_net_inet_send_pbuf_alloc(len: usize) -> *mut c_void;
    fn a20_net_inet_send_pbuf_take(p: *mut c_void, buf: *const c_void, len: usize);
    fn a20_net_inet_send_pbuf_free(p: *mut c_void);
    fn a20_net_inet_send_sockaddr_to_ip(addr: *const c_void, len: usize,
                                        ip: *mut c_void, port: *mut u16) -> i32;
    fn a20_net_inet_send_ip_lane_lock(s: *mut c_void, opts: *mut c_void) -> u64;
    fn a20_net_inet_send_lane_unlock(flags: u64);
    fn a20_net_inet_send_ip_opts_apply(s: *mut c_void, opts: *const c_void);
    fn a20_net_inet_send_udp_sendto(pcb: *mut c_void, p: *mut c_void,
                                    ip: *const c_void, port: u16) -> i32;
    fn a20_net_inet_send_udp_send(pcb: *mut c_void, p: *mut c_void) -> i32;
    fn a20_net_inet_send_udp_connected(pcb: *mut c_void) -> i32;
    fn a20_net_inet_send_raw_sendto(pcb: *mut c_void, p: *mut c_void,
                                    ip: *const c_void) -> i32;
    fn a20_net_inet_send_raw_send(pcb: *mut c_void, p: *mut c_void) -> i32;
    fn a20_net_inet_send_raw_connected(pcb: *mut c_void) -> i32;
    fn a20_net_inet_send_shared_lock(kind: i32, pcb: *mut c_void) -> u64;
    fn a20_net_inet_send_shared_unlock(kind: i32, pcb: *mut c_void, flags: u64);
    fn a20_net_inet_send_poll_locked();
}

fn zero_view() -> SendView {
    SendView {
        s: ptr::null_mut(),
        net_ns: ptr::null_mut(),
        domain: ptr::null_mut(),
        bound: ptr::null_mut(),
        connected: ptr::null_mut(),
        nonblock: ptr::null_mut(),
        send_timeout_ticks: ptr::null_mut(),
        rx_count: ptr::null_mut(),
        local: ptr::null_mut(),
        local_len: ptr::null_mut(),
        peer_addr: ptr::null_mut(),
        peer_len: ptr::null_mut(),
        peer: ptr::null_mut(),
        udp: ptr::null_mut(),
        raw: ptr::null_mut(),
    }
}

unsafe fn view_of(s: *mut c_void) -> SendView {
    let mut v = zero_view();
    a20_net_inet_send_view_init(s, &mut v);
    v
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DatagramControl {
    ifindex: u32,
    source_v4: u32,
}

/// Existing sendto callers carry no per-packet override.
#[no_mangle]
pub unsafe extern "C" fn a20_net_inet_send_udp(
    s: *mut c_void, buf: *const c_void, len: usize, flags: i32,
    addr: *const c_void, addrlen: usize, max_queue: i32,
) -> i32 {
    send_udp(s, buf, len, flags, addr, addrlen, max_queue, ptr::null())
}
#[no_mangle]
pub unsafe extern "C" fn a20_net_inet_send_udp_control(
    s: *mut c_void, buf: *const c_void, len: usize, flags: i32,
    addr: *const c_void, addrlen: usize, max_queue: i32,
    control: *const DatagramControl,
) -> i32 {
    send_udp(s, buf, len, flags, addr, addrlen, max_queue, control)
}
unsafe fn send_udp_local(
    s: *mut c_void, local_dst: *mut c_void, buf: *const c_void, len: usize,
    src_local: *const u8, src_len: usize, has_dst_addr: bool,
    max_queue: i32, dontwait: i32, send_timeout: u64,
) -> i32 {
    let mut pair = SendPair::zero();
    a20_net_inet_send_lock2(s, local_dst, &mut pair);
    if a20_net_inet_send_is_live(local_dst) == 0 {
        a20_net_inet_send_unlock2(&mut pair);
        a20_net_inet_send_free(local_dst);
        return if has_dst_addr { -ECONNREFUSED } else { -EDESTADDRREQ };
    }
    if *view_of(local_dst).rx_count >= max_queue && dontwait == 0 {
        a20_net_inet_send_unlock2(&mut pair);
        let br = a20_net_inet_send_enqueue_blocking(s, local_dst, buf, len,
                                                    src_local, src_len,
                                                    dontwait, send_timeout);
        a20_net_inet_send_free(local_dst);
        return br;
    }
    let rr = a20_net_inet_send_enqueue_locked(local_dst, buf, len, src_local, src_len);
    let mut wake_q = MaybeUninit::<WakeQ>::uninit();
    a20_net_inet_send_wakeq_init(wake_q.as_mut_ptr() as *mut c_void);
    if rr >= 0 {
        a20_net_inet_send_collect_read(local_dst, wake_q.as_mut_ptr() as *mut c_void);
    }
    a20_net_inet_send_unlock2(&mut pair);
    a20_net_inet_send_wakeq_flush(wake_q.as_mut_ptr() as *mut c_void);
    a20_net_inet_send_free(local_dst);
    rr
}

unsafe fn send_stack_datagram(
    s: *mut c_void, pcb_slot: *mut *mut c_void, kind: i32,
    buf: *const c_void, len: usize, addr: *const c_void, addrlen: usize,
    control: Option<DatagramControl>,
) -> i32 {
    let p = a20_net_inet_send_pbuf_alloc(len);
    if p.is_null() {
        return -ENOMEM;
    }
    a20_net_inet_send_pbuf_take(p, buf, len);

    let mut ip = IpBuf::new();
    let mut port: u16 = 0;
    if !addr.is_null() {
        let port_out = if kind == SHARED_UDP { &mut port as *mut u16 } else { ptr::null_mut() };
        let r = a20_net_inet_send_sockaddr_to_ip(addr, addrlen, ip.as_mut_ptr(), port_out);
        if r < 0 {
            a20_net_inet_send_pbuf_free(p);
            return r;
        }
    }

    let mut opts = OptsBuf::new();
    let lwip_flags = a20_net_inet_send_ip_lane_lock(s, opts.as_mut_ptr());
    let pcb = *pcb_slot;
    if pcb.is_null() {
        a20_net_inet_send_lane_unlock(lwip_flags);
        a20_net_inet_send_pbuf_free(p);
        return -ENOTSOCK;
    }
    let shared = a20_net_inet_send_shared_lock(kind, pcb);
    a20_net_inet_send_ip_opts_apply(s, opts.as_mut_ptr());
    let dispatched = if kind == SHARED_UDP {
        if let Some(c) = control {
            let dest = if addr.is_null() { ptr::null() } else { ip.as_mut_ptr().cast_const() };
            Some(a20_net_inet_send_udp_control_packet(pcb, p, dest, port, c.ifindex, c.source_v4))
        } else if !addr.is_null() {
            Some(a20_net_inet_send_udp_sendto(pcb, p, ip.as_mut_ptr(), port))
        } else if a20_net_inet_send_udp_connected(pcb) != 0 {
            Some(a20_net_inet_send_udp_send(pcb, p))
        } else {
            None
        }
    } else if !addr.is_null() {
        Some(a20_net_inet_send_raw_sendto(pcb, p, ip.as_mut_ptr()))
    } else if a20_net_inet_send_raw_connected(pcb) != 0 {
        Some(a20_net_inet_send_raw_send(pcb, p))
    } else {
        None
    };
    let Some(e) = dispatched else {
        a20_net_inet_send_shared_unlock(kind, pcb, shared);
        a20_net_inet_send_lane_unlock(lwip_flags);
        a20_net_inet_send_pbuf_free(p);
        return -EDESTADDRREQ;
    };
    /* The lwIP raw API retains the caller's pbuf on success and error; release
     * only this side's ownership. */
    a20_net_inet_send_pbuf_free(p);
    a20_net_inet_send_poll_locked();
    a20_net_inet_send_shared_unlock(kind, pcb, shared);
    a20_net_inet_send_lane_unlock(lwip_flags);
    if e == 0 { len as i32 } else if control.is_some() { e } else { -EIO }
}

unsafe fn send_udp(
    s: *mut c_void, buf: *const c_void, len: usize, flags: i32,
    addr: *const c_void, addrlen: usize, max_queue: i32,
    control: *const DatagramControl,
) -> i32 {
    let control = if control.is_null() { None } else { Some(ptr::read(control)) };
    /* Physical-domain UDP must use backend address/interface demultiplexing.
     * Only isolated namespaces, which expose software loopback, use frontend delivery. */
    let software_delivery = control.is_none() && a20_net_inet_send_ns_initial(s) == 0;
    let v = view_of(s);
    if len > a20_net_inet_send_buf_in_force(s) as usize {
        return -EMSGSIZE;
    }

    if *v.bound == 0 {
        let port = a20_net_inet_send_ephemeral_port();
        let result = if *v.domain == AF_INET6 {
            a20_net_inet_send_bind_v6(s, port)
        } else {
            a20_net_inet_send_bind_v4(s, port)
        };
        if result < 0 { return result; }
    }

    /* Resolve destination with no lock held; table scan walks one bucket at a time. */
    let mut src_local = MaybeUninit::<[u8; 128]>::uninit();
    let mut peer_copy = MaybeUninit::<[u8; 128]>::uninit();
    let src_len;
    let mut dst_addr: *const u8 = addr as *const u8;
    let mut dst_len = addrlen;
    let dontwait;
    let send_timeout;
    let had_peer;
    let mut local_dst: *mut c_void = ptr::null_mut();
    {
        let mut sf = 0u64;
        a20_net_inet_send_lock(s, &mut sf);
        if a20_net_inet_send_is_live(s) == 0 {
            a20_net_inet_send_unlock(s, sf);
            return -ENOTSOCK;
        }
        if dst_addr.is_null() && *v.connected != 0 {
            dst_len = *v.peer_len;
            let dst_ptr = peer_copy.as_mut_ptr() as *mut u8;
            ptr::copy_nonoverlapping(v.peer_addr, dst_ptr, dst_len);
            dst_addr = dst_ptr;
        }
        src_len = *v.local_len;
        ptr::copy_nonoverlapping(v.local, src_local.as_mut_ptr() as *mut u8, src_len);
        let peer = *v.peer;
        had_peer = !peer.is_null();
        if software_delivery && had_peer && a20_net_inet_send_is_live(peer) != 0 {
            a20_net_inet_send_ref(peer);
            local_dst = peer;
        }
        dontwait = i32::from(*v.nonblock != 0 || (flags & MSG_DONTWAIT) != 0);
        send_timeout = *v.send_timeout_ticks;
        a20_net_inet_send_unlock(s, sf);
    }
    if software_delivery && local_dst.is_null() && had_peer {
        let mut sf = 0u64;
        a20_net_inet_send_lock(s, &mut sf);
        if !(*v.peer).is_null() {
            *v.peer = ptr::null_mut();
        }
        a20_net_inet_send_unlock(s, sf);
    }
    if software_delivery && local_dst.is_null() && !dst_addr.is_null() {
        local_dst = a20_net_inet_send_find_udp_dst(s, dst_addr as *const c_void, dst_len);
    }
    let ns_result = a20_net_inet_send_namespace_target(s, dst_addr as *const c_void, dst_len);
    if ns_result < 0 {
        a20_net_inet_send_free(local_dst);
        return ns_result;
    }
    if !local_dst.is_null() {
        return send_udp_local(
            s, local_dst, buf, len, src_local.as_ptr() as *const u8, src_len,
            !dst_addr.is_null(), max_queue, dontwait, send_timeout,
        );
    }
    if a20_net_inet_send_ns_initial(s) == 0 {
        return if !dst_addr.is_null() { -ECONNREFUSED } else { -EDESTADDRREQ };
    }
    send_stack_datagram(s, v.udp, SHARED_UDP, buf, len, addr, addrlen, control)
}

/// The raw send transaction.
#[no_mangle]
pub unsafe extern "C" fn a20_net_inet_send_raw(s: *mut c_void, buf: *const c_void,
                                               len: usize, addr: *const c_void,
                                               addrlen: usize, _max_queue: i32) -> i32 {
    let v = view_of(s);
    if a20_net_inet_send_ns_initial(s) == 0 {
        return -ENETUNREACH;
    }
    if len > a20_net_inet_send_buf_in_force(s) as usize {
        return -EMSGSIZE;
    }
    send_stack_datagram(s, v.raw, SHARED_RAW, buf, len, addr, addrlen, None)
}

const ENETUNREACH: i32 = 101;

/// proc_wake_q_t is 64 items of (task, seq, reason) plus a count; the size is
/// the caller's, this is only a scratch buffer it initializes and flushes.
#[repr(C, align(16))]
struct WakeQ([u8; 2048]);

#[cfg(test)]
#[allow(static_mut_refs)]
mod tests {
    use super::*;

    #[repr(C)]
    struct Sock {
        domain: i32,
        bound: i32,
        connected: i32,
        nonblock: i32,
        send_timeout_ticks: u64,
        rx_count: i32,
        local: [u8; 128],
        local_len: usize,
        peer_addr: [u8; 128],
        peer_len: usize,
        peer: *mut Sock,
        udp: *mut c_void,
        raw: *mut c_void,
        live: i32,
        /* The view points at this slot: a temporary would leave the consumer
         * comparing a dangling value. */
        ns: *mut c_void,
    }

    impl Sock {
        const fn new() -> Sock {
            Sock {
                domain: 2,
                bound: 0,
                connected: 0,
                nonblock: 0,
                send_timeout_ticks: 0,
                rx_count: 0,
                local: [0u8; 128],
                local_len: 0,
                peer_addr: [0u8; 128],
                peer_len: 0,
                peer: ptr::null_mut(),
                udp: ptr::null_mut(),
                raw: ptr::null_mut(),
                live: 1,
                ns: 1usize as *mut c_void,
            }
        }
    }

    struct TestState {
        peer: *mut Sock,
        buf_force: u32,
        port: u16,
        bind_v4: i32,
        bind_v6: i32,
        bind_rc: i32,
        refs: i32,
        frees: i32,
        finds: i32,
        ns_target: i32,
        ns_initial: i32,
        enq_locked: i32,
        enq_blocking: i32,
        enq_rc: i32,
        collect: i32,
        pbuf_alloc: i32,
        pbuf_free: i32,
        take: i32,
        sockaddr_rc: i32,
        lane_lock: i32,
        lane_unlock: i32,
        opts_apply: i32,
        shared_lock: i32,
        shared_unlock: i32,
        send_rc: i32,
        sendto_calls: i32,
        connected_flag: i32,
        send_calls: i32,
        control_calls: i32,
        control_ifindex: u32,
        control_source: u32,
        poll: i32,
        trace: [u8; 32],
        trace_n: usize,
    }

    impl TestState {
        const fn new() -> Self {
            Self {
                peer: ptr::null_mut(), buf_force: 65535, port: 40000,
                bind_v4: 0, bind_v6: 0, bind_rc: 0, refs: 0, frees: 0, finds: 0,
                ns_target: 0, ns_initial: 1, enq_locked: 0, enq_blocking: 0,
                enq_rc: 0, collect: 0, pbuf_alloc: 0, pbuf_free: 0, take: 0,
                sockaddr_rc: 0, lane_lock: 0, lane_unlock: 0, opts_apply: 0,
                shared_lock: 0, shared_unlock: 0, send_rc: 0, sendto_calls: 0,
                connected_flag: 0, send_calls: 0, control_calls: 0,
                control_ifindex: 0, control_source: 0, poll: 0,
                trace: [0; 32], trace_n: 0,
            }
        }
    }

    static mut S_SRC: Sock = Sock::new();
    static mut T: TestState = TestState::new();

    static T_SERIAL: core::sync::atomic::AtomicBool =
        core::sync::atomic::AtomicBool::new(false);

    struct Serial;

    impl Drop for Serial {
        fn drop(&mut self) {
            T_SERIAL.store(false, core::sync::atomic::Ordering::Release);
        }
    }

    fn serial() -> Serial {
        while T_SERIAL.swap(true, core::sync::atomic::Ordering::Acquire) {
            core::hint::spin_loop();
        }
        Serial
    }

    unsafe fn trace(tag: u8) {
        if T.trace_n < T.trace.len() {
            T.trace[T.trace_n] = tag;
            T.trace_n += 1;
        }
    }

    unsafe fn reset() {
        S_SRC = Sock::new();
        T = TestState::new();
    }

    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_view_init(s: *mut c_void,
                                                     out: *mut SendView) {
        let k = &mut *(s as *mut Sock);
        *out = SendView {
            s,
            net_ns: &mut k.ns,
            domain: &mut k.domain,
            bound: &mut k.bound,
            connected: &mut k.connected,
            nonblock: &mut k.nonblock,
            send_timeout_ticks: &mut k.send_timeout_ticks,
            rx_count: &mut k.rx_count,
            local: k.local.as_mut_ptr(),
            local_len: &mut k.local_len,
            peer_addr: k.peer_addr.as_mut_ptr(),
            peer_len: &mut k.peer_len,
            peer: &mut k.peer as *mut *mut Sock as *mut *mut c_void,
            udp: &mut k.udp,
            raw: &mut k.raw,
        };
    }

    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_lock(_s: *mut c_void, _f: *mut u64) {}
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_unlock(_s: *mut c_void, _f: u64) {}
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_lock2(_a: *mut c_void, _b: *mut c_void,
                                                 pair: *mut SendPair) {
        (*pair).flags = 1;
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_unlock2(pair: *mut SendPair) {
        assert_eq!((*pair).flags, 1);
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_is_live(s: *mut c_void) -> i32 {
        (*(s as *const Sock)).live
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_ref(_s: *mut c_void) { T.refs += 1; }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_free(_s: *mut c_void) { T.frees += 1; }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_buf_in_force(_s: *mut c_void) -> u32 { T.buf_force }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_ephemeral_port() -> u16 { T.port }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_bind_v4(s: *mut c_void, port: u16) -> i32 {
        assert_eq!(port, T.port);
        T.bind_v4 += 1;
        if T.bind_rc < 0 { return T.bind_rc; }
        (*(s as *mut Sock)).bound = 1;
        0
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_bind_v6(s: *mut c_void, port: u16) -> i32 {
        assert_eq!(port, T.port);
        T.bind_v6 += 1;
        if T.bind_rc < 0 { return T.bind_rc; }
        (*(s as *mut Sock)).bound = 1;
        0
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_find_udp_dst(_s: *mut c_void, _a: *const c_void, _l: usize) -> *mut c_void {
        T.finds += 1;
        T.peer as *mut c_void
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_namespace_target(_s: *mut c_void, _a: *const c_void, _l: usize) -> i32 { T.ns_target }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_ns_initial(_s: *mut c_void) -> i32 { T.ns_initial }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_enqueue_locked(_d: *mut c_void, _b: *const c_void, _l: usize, _sl: *const u8, _sln: usize) -> i32 {
        T.enq_locked += 1; trace(b'L'); T.enq_rc
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_enqueue_blocking(_s: *mut c_void, _d: *mut c_void, _b: *const c_void, _l: usize, _sl: *const u8, _sln: usize, _dw: i32, _t: u64) -> i32 {
        T.enq_blocking += 1; trace(b'B'); T.enq_rc
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_collect_read(_d: *mut c_void, _w: *mut c_void) { T.collect += 1; }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_wakeq_init(_w: *mut c_void) {}
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_wakeq_flush(_w: *mut c_void) {}
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_pbuf_alloc(_len: usize) -> *mut c_void {
        T.pbuf_alloc += 1; 8usize as *mut c_void
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_pbuf_take(_p: *mut c_void, _b: *const c_void, _l: usize) { T.take += 1; }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_pbuf_free(_p: *mut c_void) { T.pbuf_free += 1; trace(b'F'); }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_sockaddr_to_ip(_a: *const c_void, _l: usize, _ip: *mut c_void, _port: *mut u16) -> i32 { T.sockaddr_rc }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_ip_lane_lock(_s: *mut c_void, _o: *mut c_void) -> u64 {
        T.lane_lock += 1; trace(b'A'); 3
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_lane_unlock(flags: u64) {
        assert_eq!(flags, 3); T.lane_unlock += 1; trace(b'Z');
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_ip_opts_apply(_s: *mut c_void, _o: *const c_void) {
        T.opts_apply += 1; trace(b'O');
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_udp_control_packet(
        _pcb: *mut c_void, _p: *mut c_void, _dest: *const c_void,
        _port: u16, ifindex: u32, source: u32,
    ) -> i32 {
        T.control_calls += 1; T.control_ifindex = ifindex; T.control_source = source; T.send_rc
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_udp_sendto(_p: *mut c_void, _b: *mut c_void, _ip: *const c_void, _port: u16) -> i32 {
        T.sendto_calls += 1; trace(b'S'); T.send_rc
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_udp_send(_p: *mut c_void, _b: *mut c_void) -> i32 {
        T.send_calls += 1; trace(b'C'); T.send_rc
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_udp_connected(_pcb: *mut c_void) -> i32 { T.connected_flag }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_raw_sendto(_p: *mut c_void, _b: *mut c_void, _ip: *const c_void) -> i32 {
        T.sendto_calls += 1; trace(b'S'); T.send_rc
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_raw_send(_p: *mut c_void, _b: *mut c_void) -> i32 {
        T.send_calls += 1; trace(b'C'); T.send_rc
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_raw_connected(_pcb: *mut c_void) -> i32 { T.connected_flag }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_shared_lock(_k: i32, _p: *mut c_void) -> u64 {
        T.shared_lock += 1; trace(b'H'); 5
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_shared_unlock(_k: i32, _p: *mut c_void, flags: u64) {
        assert_eq!(flags, 5); T.shared_unlock += 1; trace(b'X');
    }
    #[no_mangle]
    unsafe extern "C" fn a20_net_inet_send_poll_locked() { T.poll += 1; trace(b'P'); }

    /// A UDP socket with a pcb, so the stack path can reach the send call.
    unsafe fn udp_src() -> *mut Sock {
        let s = ptr::addr_of_mut!(S_SRC);
        (*s).udp = 16usize as *mut c_void;
        (*s).bound = 1;
        s
    }

    #[test]
    fn packet_control_bypasses_local_shortcut_and_releases_on_error() {
        unsafe {
            let _serial = serial();
            for result in [0, -19, -99] {
                reset();
                let s = udp_src();
                let mut peer = Sock::new();
                (*s).peer = &mut peer;
                (*s).connected = 1;
                let control = DatagramControl { ifindex: 4, source_v4: 0x0100140a };
                T.send_rc = result;
                assert_eq!(a20_net_inet_send_udp_control(
                    s.cast(), ptr::null(), 17, 0, ptr::null(), 0, 4, &control,
                ), if result == 0 { 17 } else { result });
                assert_eq!((T.control_calls, T.control_ifindex, T.control_source),
                           (1, 4, 0x0100140a));
                assert_eq!((T.send_calls, T.sendto_calls, T.finds, T.enq_locked),
                           (0, 0, 0, 0));
                assert_eq!((T.pbuf_alloc, T.pbuf_free, T.lane_unlock,
                            T.shared_unlock), (1, 1, 1, 1));
                assert_eq!((*s).peer, &mut peer as *mut Sock);
            }
        }
    }

    #[test]
    fn physical_domain_uses_native_demultiplexing_despite_cached_peer() {
        unsafe {
            let _serial = serial();
            reset();
            let s = udp_src();
            let mut peer = Sock::new();
            (*s).peer = &mut peer;
            (*s).connected = 1;
            T.connected_flag = 1;
            assert_eq!(a20_net_inet_send_udp(
                s.cast(), ptr::null(), 12, 0, ptr::null(), 0, 4,
            ), 12);
            assert_eq!((T.send_calls, T.finds, T.enq_locked), (1, 0, 0));
        }
    }

    #[test]
    fn the_send_ceiling_is_checked_before_anything_else() {
        unsafe {
            let _serial = serial();
            reset();
            let s = udp_src();
            T.buf_force = 8;
            assert_eq!(a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 9, 0,
                                             ptr::null(), 0, 4), -EMSGSIZE);
            assert_eq!((T.pbuf_alloc, T.bind_v4, T.enq_locked), (0, 0, 0));
        }
    }

    #[test]
    fn an_unbound_socket_binds_lazily_per_family() {
        unsafe {
            let _serial = serial();
            reset();
            let s = udp_src();
            (*s).bound = 0;
            let _ = a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 1, 0,
                                          ptr::null(), 0, 4);
            assert_eq!((T.bind_v4, T.bind_v6), (1, 0));
            reset();
            let s = udp_src();
            (*s).bound = 0;
            (*s).domain = AF_INET6;
            let _ = a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 1, 0,
                                          ptr::null(), 0, 4);
            assert_eq!((T.bind_v4, T.bind_v6), (0, 1));
        }
    }

    #[test]
    fn failed_implicit_bind_stops_before_allocating_or_sending() {
        unsafe {
            let _serial = serial();
            for family in [2, AF_INET6] {
                reset();
                let s = udp_src();
                (*s).domain = family;
                (*s).bound = 0;
                T.bind_rc = -98;
                assert_eq!(a20_net_inet_send_udp(s.cast(), ptr::null(), 1, 0,
                                                 ptr::null(), 0, 4), -98);
                assert_eq!((*s).bound, 0);
                assert_eq!((T.pbuf_alloc, T.sendto_calls, T.send_calls), (0, 0, 0));
            }
        }
    }

    #[test]
    fn the_connected_peer_is_used_and_a_stale_one_is_dropped() {
        unsafe {
            let _serial = serial();
            reset();
            T.ns_initial = 0;
            let s = udp_src();
            let mut peer = Sock::new();
            T.peer = &mut peer;
            (*s).connected = 1;
            (*s).peer = &mut peer;
            (*s).peer_len = 4;
            let _ = a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 1, 0,
                                          ptr::null(), 0, 4);
            assert_eq!((T.refs, T.finds), (1, 0));
            assert_eq!(T.enq_locked, 1);

            reset();
            T.ns_initial = 0;
            let s = udp_src();
            let mut peer = Sock::new();
            peer.live = 0;
            T.peer = &mut peer;
            (*s).connected = 1;
            (*s).peer = &mut peer;
            (*s).peer_len = 4;
            let _ = a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 1, 0,
                                          ptr::null(), 0, 4);
            assert!((*s).peer.is_null());
            assert_eq!(T.finds, 1);
        }
    }

    #[test]
    fn a_full_local_queue_blocks_unless_dontwait() {
        unsafe {
            let _serial = serial();
            reset();
            T.ns_initial = 0;
            let s = udp_src();
            let mut peer = Sock::new();
            peer.rx_count = 4;
            T.peer = &mut peer;
            (*s).connected = 1;
            (*s).peer = &mut peer;
            (*s).peer_len = 4;
            let _ = a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 1, 0,
                                          ptr::null(), 0, 4);
            assert_eq!((T.enq_blocking, T.enq_locked), (1, 0));

            reset();
            T.ns_initial = 0;
            let s = udp_src();
            let mut peer = Sock::new();
            peer.rx_count = 4;
            T.peer = &mut peer;
            (*s).connected = 1;
            (*s).peer = &mut peer;
            (*s).peer_len = 4;
            let _ = a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 1,
                                          MSG_DONTWAIT, ptr::null(), 0, 4);
            assert_eq!((T.enq_blocking, T.enq_locked, T.collect), (0, 1, 1));
        }
    }

    #[test]
    fn a_dead_local_destination_is_refused_after_the_reference() {
        unsafe {
            let _serial = serial();
            reset();
            T.ns_initial = 0;
            let s = udp_src();
            let mut peer = Sock::new();
            peer.live = 0;
            T.peer = &mut peer;
            (*s).connected = 1;
            (*s).peer = &mut peer;
            (*s).peer_len = 4;
            assert_eq!(a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 1, 0,
                                             ptr::null(), 0, 4), -ECONNREFUSED);
            assert_eq!(T.frees, 1);
        }
    }

    #[test]
    fn a_non_initial_namespace_without_a_local_target_is_refused() {
        unsafe {
            let _serial = serial();
            reset();
            let s = udp_src();
            T.ns_initial = 0;
            assert_eq!(a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 1, 0,
                                             ptr::null(), 0, 4), -EDESTADDRREQ);
            assert_eq!(T.pbuf_alloc, 0);
        }
    }

    #[test]
    fn the_stack_path_orders_snapshot_lane_shared_and_poll() {
        unsafe {
            let _serial = serial();
            reset();
            let s = udp_src();
            (*s).local_len = 4;
            let addr = 1u8;
            assert_eq!(a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 7, 0,
                                             &addr as *const u8 as *const c_void,
                                             16, 4), 7);
            assert_eq!(&T.trace[..6], &[b'A', b'H', b'O', b'S', b'F', b'P']);
            assert_eq!((T.shared_unlock, T.lane_unlock), (1, 1));
            assert_eq!((T.pbuf_alloc, T.take), (1, 1));
        }
    }

    #[test]
    fn the_stack_path_uses_the_connected_send_or_refuses() {
        unsafe {
            let _serial = serial();
            reset();
            let s = udp_src();
            (*s).connected = 1;
            T.connected_flag = 1;
            assert_eq!(a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 5, 0,
                                             ptr::null(), 0, 4), 5);
            assert_eq!(T.send_calls, 1);

            reset();
            let s = udp_src();
            assert_eq!(a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 5, 0,
                                             ptr::null(), 0, 4), -EDESTADDRREQ);
            assert_eq!((T.pbuf_free, T.shared_unlock, T.lane_unlock), (1, 1, 1));
            assert_eq!(T.poll, 0);
        }
    }

    #[test]
    fn the_stack_path_maps_statuses_and_conversion_errors() {
        unsafe {
            let _serial = serial();
            reset();
            let s = udp_src();
            T.send_rc = -1;
            (*s).connected = 1;
            T.connected_flag = 1;
            assert_eq!(a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 5, 0,
                                             ptr::null(), 0, 4), -EIO);

            reset();
            let s = udp_src();
            T.sockaddr_rc = -22;
            let addr = 1u8;
            assert_eq!(a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 5, 0,
                                             &addr as *const u8 as *const c_void,
                                             16, 4), -22);
            assert_eq!((T.pbuf_free, T.lane_lock), (1, 0));

            reset();
            let s = udp_src();
            (*s).udp = ptr::null_mut();
            assert_eq!(a20_net_inet_send_udp(s as *mut c_void, ptr::null(), 5, 0,
                                             ptr::null(), 0, 4), -ENOTSOCK);
            assert_eq!((T.pbuf_free, T.lane_unlock), (1, 1));
        }
    }

    #[test]
    fn raw_refuses_a_foreign_namespace_before_anything_else() {
        unsafe {
            let _serial = serial();
            reset();
            let s = ptr::addr_of_mut!(S_SRC);
            (*s).raw = 16usize as *mut c_void;
            T.ns_initial = 0;
            T.buf_force = 8;
            assert_eq!(a20_net_inet_send_raw(s as *mut c_void, ptr::null(), 9,
                                             ptr::null(), 0, 4), -ENETUNREACH);
            assert_eq!(T.pbuf_alloc, 0);
        }
    }

    #[test]
    fn raw_orders_the_same_way_and_refuses_without_a_destination() {
        unsafe {
            let _serial = serial();
            reset();
            let s = ptr::addr_of_mut!(S_SRC);
            (*s).raw = 16usize as *mut c_void;
            let addr = 1u8;
            assert_eq!(a20_net_inet_send_raw(s as *mut c_void, ptr::null(), 3,
                                             &addr as *const u8 as *const c_void,
                                             8, 4), 3);
            assert_eq!(&T.trace[..6], &[b'A', b'H', b'O', b'S', b'F', b'P']);

            reset();
            let s = ptr::addr_of_mut!(S_SRC);
            (*s).raw = 16usize as *mut c_void;
            assert_eq!(a20_net_inet_send_raw(s as *mut c_void, ptr::null(), 3,
                                             ptr::null(), 0, 4), -EDESTADDRREQ);
            assert_eq!((T.pbuf_free, T.shared_unlock, T.lane_unlock), (1, 1, 1));

            reset();
            let s = ptr::addr_of_mut!(S_SRC);
            assert_eq!(a20_net_inet_send_raw(s as *mut c_void, ptr::null(), 3,
                                             ptr::null(), 0, 4), -ENOTSOCK);
            assert_eq!((T.pbuf_free, T.lane_unlock), (1, 1));
        }
    }
}
