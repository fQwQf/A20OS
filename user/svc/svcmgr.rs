//! Selectable Rust implementation of the system service supervisor.
//!
//! Rust owns the manifest service records, generation-tagged watches,
//! registry publication decision, health state, restart budget and retirement
//! transitions. `svcmgr_rust_abi.c` contains only Native SDK/syscall adapters
//! and the spawn resource transaction.
#![cfg_attr(not(test), no_std)]
#![cfg_attr(not(test), no_main)]

use core::ffi::{c_char, c_int};
#[cfg(not(test))]
use core::panic::PanicInfo;

#[path = "svcmgr_lifecycle.rs"]
mod lifecycle;
#[allow(dead_code)]
mod idl {
    include!(env!("A20_IDL_RUST_BINDINGS"));
}

// The supervisor is shared across Native targets.  Image paths, principals
// and registry routes come from /etc/a20/services.conf; the shared C parser
// expands the architecture tag, so no service table lives in this binary.
const MAX_SERVICES: usize = 8;
const NAME_MAX: usize = 32;
const PATH_MAX: usize = 128;
const ARGS_MAX: usize = 160;

type Handle = u32;
const A20_OK: i64 = 0;
const HANDLE_NULL: Handle = u32::MAX;
const EXIT_FAIL: c_int = 1;
const SIGKILL: u32 = 9; // verified Native task-kill signal ABI
const WOULD_BLOCK: i64 = -18;
const REGISTRY_TAG: u64 = 0x5253_5643_0000_0001;
const REG_OP_LOOKUP: u32 = 1;
const REG_OP_LOOKUP_DIRECT: u32 = 3;
const REG_OP_MINT_DIRECT: u32 = 4;
const EVENT_EXITED: u32 = 7;
const EVENT_MESSAGE_READY: u32 = 8;
const BACKOFF_MS: u64 = 50;

#[repr(C)]
#[derive(Clone, Copy)]
struct Event {
    user_data: u64,
    data0: u64,
}

extern "C" {
    fn a20_svcmgr_startup(out_stdout: *mut Handle, out_root: *mut Handle) -> i64;
    fn a20_svcmgr_registry_claim() -> i64;
    fn a20_svcmgr_event_queue_create(out_queue: *mut Handle) -> i64;
    fn a20_svcmgr_event_watch(queue: Handle, target: Handle, mask: u64, user_data: u64) -> i64;
    fn a20_svcmgr_event_cancel(queue: Handle, target: Handle) -> i64;
    fn a20_svcmgr_event_wait(queue: Handle, timeout_ns: u64, out_event: *mut Event) -> i64;
    fn a20_svcmgr_channel_create(out_endpoints: *mut Handle) -> i64;
    fn a20_svcmgr_path_open(path: *const c_char, out_image: *mut Handle) -> i64;
    fn a20_svcmgr_task_spawn(
        image: Handle,
        root: Handle,
        argv: *const *const c_char,
        argc: u32,
        service_child: Handle,
        service_slot: u32,
        ping_child: Handle,
        ping_slot: u32,
        stdout_handle: Handle,
        uid: u32,
        gid: u32,
        caps: u64,
        max_handles: u32,
        max_memory_mb: u32,
        max_nproc: u32,
        max_vmo_pages: u32,
        cpu_quota_us: u32,
        cpu_period_us: u32,
        out_task: *mut Handle,
    ) -> i64;
    fn a20_svcmgr_peer_creds(endpoint: Handle, out: *mut PeerCreds) -> i64;
    fn a20_svcmgr_mint_handle(
        source: Handle,
        rights: u32,
        op_budget: u32,
        ttl_ms: u32,
        out_minted: *mut Handle,
        out_rights: *mut u32,
    ) -> i64;
    fn a20_svcmgr_registry_reply_rights_to(
        reply_endpoint: Handle,
        status: i64,
        service_endpoint: Handle,
        has_endpoint: u32,
        transfer_rights: u32,
    ) -> i64;
    fn a20_svcmgr_channel_send(endpoint: Handle, bytes: *const u8, length: u32) -> i64;
    fn a20_svcmgr_registry_recv(
        endpoint: Handle,
        bytes: *mut u8,
        capacity: u32,
        out_length: *mut u32,
        handles: *mut Handle,
        handle_capacity: u32,
        out_handle_count: *mut u32,
    ) -> i64;
    fn a20_svcmgr_registry_reply(
        endpoint: Handle,
        status: i64,
        service_endpoint: Handle,
        has_endpoint: u32,
    ) -> i64;
    fn a20_svcmgr_registry_reply_to(
        reply_endpoint: Handle,
        status: i64,
        service_endpoint: Handle,
        has_endpoint: u32,
    ) -> i64;
    fn a20_svcmgr_close(handle: Handle) -> i64;
    fn a20_svcmgr_task_kill(task: Handle, signal: u32) -> i64;
    fn a20_svcmgr_task_wait(task: Handle, out_exit_code: *mut i32) -> i64;
    fn a20_svcmgr_now_ms() -> u64;
    fn a20_svcmgr_sleep_ms(milliseconds: u64) -> i64;
    fn a20_svcmgr_write(output: Handle, bytes: *const u8, length: u32);
    fn a20_svcmgr_read_cmdline(
        out_bytes: *mut u8,
        capacity: u32,
        out_length: *mut u32,
    ) -> i64;
    fn a20_svcmgr_manifest_load(
        entries: *mut Definition,
        capacity: u32,
        ufsd_blk: u32,
        out_count: *mut u32,
        err: *mut u8,
        err_cap: u32,
    ) -> i64;
    fn a20_svcmgr_spawn_linux(
        path: *const c_char,
        root: Handle,
        out_task: *mut Handle,
    ) -> i64;
    fn a20_svcmgr_panic_exit(code: i32) -> !;
}

#[repr(C)]
#[derive(Clone, Copy)]
struct Definition {
    name: [u8; NAME_MAX],
    path: [u8; PATH_MAX],
    args: [u8; ARGS_MAX],
    endpoint_slot: u32,
    uid: u32,
    gid: u32,
    allowed_uid: u32,
    allowed_gid: u32,
    caps: u64,
    allowed_caps: u64,
    ping_kind: u8,
    linux_abi: u8,
    reserved: [u8; 2],
    max_handles: u32,
    max_memory_mb: u32,
    max_nproc: u32,
    max_vmo_pages: u32,
    cpu_quota_us: u32,
    cpu_period_us: u32,
}

impl Definition {
    const fn empty() -> Self {
        Self {
            name: [0; NAME_MAX],
            path: [0; PATH_MAX],
            args: [0; ARGS_MAX],
            endpoint_slot: 0,
            uid: 0,
            gid: 0,
            allowed_uid: 0,
            allowed_gid: 0,
            caps: 0,
            allowed_caps: 0,
            ping_kind: 0,
            linux_abi: 0,
            reserved: [0; 2],
            max_handles: 0,
            max_memory_mb: 0,
            max_nproc: 0,
            max_vmo_pages: 0,
            cpu_quota_us: 0,
            cpu_period_us: 0,
        }
    }
}

const ANY_UID: u32 = u32::MAX;
const ANY_GID: u32 = u32::MAX;
const PEER_MAX_GROUPS: usize = 32;
const PING_ECHO: u8 = 0;
const PING_TIME: u8 = 1;
const PING_NONE: u8 = 2;

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct PeerCreds {
    valid: u32,
    pid: i32,
    uid: i32,
    euid: i32,
    gid: i32,
    egid: i32,
    ngroups: u32,
    groups: [u32; PEER_MAX_GROUPS],
    cap_effective: u64,
    cap_permitted: u64,
    cap_ambient: u64,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
struct UfsdBlockConfig {
    index: u32,
    from_cmdline: bool,
}

const DEFAULT_UFSD_BLOCK: u32 = 1;
const MAX_UFSD_BLOCK: u32 = 15;

/// Parse the manager-owned block-device policy from raw `/proc/cmdline` bytes.
/// C only reads the file; checked decimal parsing and the accepted range live here.
fn parse_ufsd_block_config(command_line: &[u8]) -> UfsdBlockConfig {
    const KEY: &[u8] = b"a20.ufsd_blk=";
    let mut config = UfsdBlockConfig {
        index: DEFAULT_UFSD_BLOCK,
        from_cmdline: false,
    };
    let mut cursor = 0;
    while cursor < command_line.len() {
        while command_line
            .get(cursor)
            .map_or(false, |byte| matches!(*byte, b' ' | b'\t' | b'\n'))
        {
            cursor += 1;
        }
        let start = cursor;
        while command_line
            .get(cursor)
            .map_or(false, |byte| !matches!(*byte, b' ' | b'\t' | b'\n'))
        {
            cursor += 1;
        }
        if start == cursor {
            break;
        }
        if let Some(index) = parse_ufsd_block_token(command_line, start, cursor, KEY) {
            config.index = index;
            config.from_cmdline = true;
        }
    }
    config
}

fn parse_ufsd_block_token(bytes: &[u8], start: usize, end: usize, key: &[u8]) -> Option<u32> {
    let value_start = start.checked_add(key.len())?;
    if value_start >= end {
        return None;
    }
    for (offset, expected) in key.iter().enumerate() {
        if bytes.get(start.checked_add(offset)?).copied() != Some(*expected) {
            return None;
        }
    }
    let mut value = 0u32;
    for cursor in value_start..end {
        let byte = bytes.get(cursor).copied()?;
        if !byte.is_ascii_digit() {
            return None;
        }
        value = value.checked_mul(10)?.checked_add((byte - b'0') as u32)?;
        if value > MAX_UFSD_BLOCK {
            return None;
        }
    }
    (value != 0).then_some(value)
}

fn load_ufsd_block_config() -> (UfsdBlockConfig, i64) {
    let mut bytes = [0u8; 512];
    let mut length = 0u32;
    let status = unsafe {
        a20_svcmgr_read_cmdline(bytes.as_mut_ptr(), bytes.len() as u32, &mut length)
    };
    let config = if status < 0 {
        UfsdBlockConfig {
            index: DEFAULT_UFSD_BLOCK,
            from_cmdline: false,
        }
    } else {
        let length = (length as usize).min(bytes.len());
        parse_ufsd_block_config(&bytes[..length])
    };
    (config, status)
}

struct Service {
    def: Definition,
    index: u8,
    task: OwnedHandle,
    client_ep: OwnedHandle,
    ping_ep: OwnedHandle,
    restart_after_retire: bool,
    retired_exit_code: Option<i32>,
    life: lifecycle::Lifecycle,
}

#[derive(Clone, Copy)]
struct PendingReply {
    status: i64,
    service_index: u8,
    generation: u32,
}

impl PendingReply {
    const EMPTY: Self = Self {
        status: -1,
        service_index: 0,
        generation: 0,
    };
}

struct ReplyQueue {
    entries: [PendingReply; 16],
    head: usize,
    len: usize,
}

impl ReplyQueue {
    const fn new() -> Self {
        Self {
            entries: [PendingReply::EMPTY; 16],
            head: 0,
            len: 0,
        }
    }

    fn push(&mut self, reply: PendingReply) -> bool {
        if self.len == self.entries.len() {
            return false;
        }
        let tail = (self.head + self.len) % self.entries.len();
        self.entries[tail] = reply;
        self.len += 1;
        true
    }

    fn front(&self) -> Option<PendingReply> {
        if self.len == 0 {
            None
        } else {
            Some(self.entries[self.head])
        }
    }

    fn pop(&mut self) {
        if self.len == 0 {
            return;
        }
        self.entries[self.head] = PendingReply::EMPTY;
        self.head = (self.head + 1) % self.entries.len();
        self.len -= 1;
    }
}

impl Service {
    const fn new(def: Definition, index: u8) -> Self {
        Self {
            def,
            index,
            task: OwnedHandle::none(),
            client_ep: OwnedHandle::none(),
            ping_ep: OwnedHandle::none(),
            restart_after_retire: false,
            retired_exit_code: None,
            life: lifecycle::Lifecycle::boot(),
        }
    }
}

/// A manager-owned handle. Ownership moves into Service only after both
/// generation event watches have been installed successfully.
struct OwnedHandle(Handle);

impl OwnedHandle {
    const fn none() -> Self {
        Self(HANDLE_NULL)
    }
    fn new(handle: Handle) -> Self {
        Self(handle)
    }
    fn raw(&self) -> Handle {
        self.0
    }
    fn take(&mut self) -> Handle {
        let handle = self.0;
        self.0 = HANDLE_NULL;
        handle
    }

    fn close(&mut self) -> i64 {
        if self.0 == HANDLE_NULL {
            return 0;
        }
        let status = unsafe { a20_svcmgr_close(self.0) };
        if status >= 0 {
            self.0 = HANDLE_NULL;
        }
        status
    }
}

impl Drop for OwnedHandle {
    fn drop(&mut self) {
        if self.0 != HANDLE_NULL {
            unsafe {
                let _ = a20_svcmgr_close(self.0);
            }
            self.0 = HANDLE_NULL;
        }
    }
}

struct SpawnAttempt {
    image: OwnedHandle,
    task: OwnedHandle,
    service_parent: OwnedHandle,
    service_child: OwnedHandle,
    ping_parent: OwnedHandle,
    ping_child: OwnedHandle,
}

impl SpawnAttempt {
    const fn new() -> Self {
        Self {
            image: OwnedHandle::none(),
            task: OwnedHandle::none(),
            service_parent: OwnedHandle::none(),
            service_child: OwnedHandle::none(),
            ping_parent: OwnedHandle::none(),
            ping_child: OwnedHandle::none(),
        }
    }
}

fn write(output: Handle, text: &[u8]) {
    unsafe {
        a20_svcmgr_write(output, text.as_ptr(), text.len() as u32);
    }
}

fn write_u64(output: Handle, value: u64) {
    // u64 needs at most 20 decimal digits; fill from the tail without Rust
    // slice indexing so the freestanding link does not need core's hosted
    // bounds-panic formatter.
    let mut bytes = [0u8; 20];
    let mut cursor = bytes.len();
    let mut n = value;
    if n == 0 {
        cursor -= 1;
        unsafe { bytes.as_mut_ptr().add(cursor).write(b'0') };
    }
    while n != 0 {
        cursor -= 1;
        unsafe { bytes.as_mut_ptr().add(cursor).write(b'0' + (n % 10) as u8) };
        n /= 10;
    }
    let digits = unsafe {
        core::slice::from_raw_parts(bytes.as_ptr().add(cursor), bytes.len() - cursor)
    };
    write(output, digits);
}

fn log_status(output: Handle, prefix: &[u8], status: i64) {
    write(output, prefix);
    write(output, b" st=-");
    write_u64(output, status.unsigned_abs());
    write(output, b"\n");
}

fn write_name(output: Handle, name: &[u8]) {
    // `Definition.name` is a NUL-terminated C string for ABI interop; logs
    // must not leak the terminator (the C manager prints with `%s`).
    let len = name.iter().position(|b| *b == 0).unwrap_or(name.len());
    write(output, &name[..len]);
}

fn log_named(output: Handle, prefix: &[u8], service: &Service) {
    write(output, prefix);
    write_name(output, &service.def.name);
    write(output, b"\n");
}

/// Split a private copy of the manifest-provided argv tail.  The service
/// record itself must stay intact so a crash restart sees the original string.
/// The kernel copies the strings before spawn returns.
fn build_argv(
    path: *const c_char,
    args: &mut [u8; ARGS_MAX],
    argv: &mut [*const c_char; 10],
) -> u32 {
    argv[0] = path;
    let args = args.as_mut_ptr();
    let mut n = 1usize;
    let mut i = 0usize;
    while i < ARGS_MAX {
        let byte = unsafe { *args.add(i) };
        if byte == 0 {
            break;
        }
        if byte == b' ' || byte == b'\t' {
            i += 1;
            continue;
        }
        if n + 1 >= argv.len() {
            break;
        }
        argv[n] = unsafe { args.add(i) }.cast::<c_char>();
        n += 1;
        while i < ARGS_MAX {
            let byte = unsafe { *args.add(i) };
            if byte == 0 {
                break;
            }
            if byte == b' ' || byte == b'\t' {
                unsafe { *args.add(i) = 0 };
                i += 1;
                break;
            }
            i += 1;
        }
    }
    argv[n] = core::ptr::null();
    n as u32
}

fn spawn_linux(
    service: &mut Service,
    root: Handle,
    output: Handle,
    queue: Handle,
) -> i64 {
    let Some(generation) = service.life.next_generation() else {
        service.life.state = lifecycle::State::Failed;
        return -1;
    };
    let mut task = HANDLE_NULL;
    let status = unsafe {
        a20_svcmgr_spawn_linux(service.def.path.as_ptr().cast::<c_char>(), root, &mut task)
    };
    if status < 0 {
        service.life.state = lifecycle::State::Failed;
        return status;
    }

    let watch = unsafe {
        a20_svcmgr_event_watch(
            queue,
            task,
            1u64 << EVENT_EXITED,
            lifecycle::exit_tag(service.index, generation),
        )
    };
    let mut owned = OwnedHandle::new(task);
    if watch < 0 || !service.life.spawned(generation, unsafe { a20_svcmgr_now_ms() }) {
        let kill = unsafe { a20_svcmgr_task_kill(task, SIGKILL) };
        let mut code = 0;
        let waited = unsafe { a20_svcmgr_task_wait(task, &mut code) };
        if kill < 0 || waited != 1 {
            // Keep the only supervision handle if the process has not been
            // confirmed dead; shutdown retries the same retirement path.
            service.task = OwnedHandle::new(owned.take());
            service.life.retirement_started();
            service.restart_after_retire = false;
            return if watch < 0 { watch } else { -1 };
        }
        let _ = unsafe { a20_svcmgr_event_cancel(queue, task) };
        let _ = owned.close();
        if watch < 0 {
            return watch;
        }
        service.life.state = lifecycle::State::Failed;
        return -1;
    }

    service.task = OwnedHandle::new(owned.take());
    service.client_ep = OwnedHandle::none();
    service.ping_ep = OwnedHandle::none();
    service.retired_exit_code = None;
    let _ = output;
    A20_OK
}

fn spawn_one(service: &mut Service, root: Handle, output: Handle, queue: Handle) -> i64 {
    if service.def.linux_abi != 0 {
        return spawn_linux(service, root, output, queue);
    }

    let Some(generation) = service.life.next_generation() else {
        service.life.state = lifecycle::State::Failed;
        return -1;
    };
    let path = service.def.path.as_ptr().cast::<c_char>();
    let mut args_buf = service.def.args;
    let mut argv = [core::ptr::null::<c_char>(); 10];
    let argc = build_argv(path, &mut args_buf, &mut argv);

    let mut attempt = SpawnAttempt::new();
    let mut pair = [HANDLE_NULL; 2];
    let status = unsafe { a20_svcmgr_channel_create(pair.as_mut_ptr()) };
    if status < 0 {
        return status;
    }
    attempt.service_parent = OwnedHandle::new(pair[0]);
    attempt.service_child = OwnedHandle::new(pair[1]);
    pair = [HANDLE_NULL; 2];
    let status = unsafe { a20_svcmgr_channel_create(pair.as_mut_ptr()) };
    if status < 0 {
        return status;
    }
    attempt.ping_parent = OwnedHandle::new(pair[0]);
    attempt.ping_child = OwnedHandle::new(pair[1]);
    let mut image = HANDLE_NULL;
    let status = unsafe { a20_svcmgr_path_open(path, &mut image) };
    if status < 0 {
        return status;
    }
    attempt.image = OwnedHandle::new(image);
    let mut task = HANDLE_NULL;
    let status = unsafe {
        a20_svcmgr_task_spawn(
            attempt.image.raw(),
            root,
            argv.as_ptr(),
            argc,
            attempt.service_child.raw(),
            service.def.endpoint_slot,
            attempt.ping_child.raw(),
            idl::A20_SVC_PING_SLOT as u32,
            output,
            service.def.uid,
            service.def.gid,
            service.def.caps,
            service.def.max_handles,
            service.def.max_memory_mb,
            service.def.max_nproc,
            service.def.max_vmo_pages,
            service.def.cpu_quota_us,
            service.def.cpu_period_us,
            &mut task,
        )
    };
    if status < 0 {
        return status;
    }
    attempt.task = OwnedHandle::new(task);

    let exit_tag = lifecycle::exit_tag(service.index, generation);
    let ping_tag = lifecycle::pong_tag(service.index, generation);
    let watch_exit = unsafe { a20_svcmgr_event_watch(queue, task, 1u64 << EVENT_EXITED, exit_tag) };
    if watch_exit < 0 {
        if !retire_attempt(&mut attempt, queue, output) {
            adopt_retiring_attempt(service, &mut attempt);
        }
        return watch_exit;
    }
    let watch_ping = unsafe {
        a20_svcmgr_event_watch(
            queue,
            attempt.ping_parent.raw(),
            1u64 << EVENT_MESSAGE_READY,
            ping_tag,
        )
    };
    if watch_ping < 0 {
        if !retire_attempt(&mut attempt, queue, output) {
            adopt_retiring_attempt(service, &mut attempt);
        }
        return watch_ping;
    }
    if !service
        .life
        .spawned(generation, unsafe { a20_svcmgr_now_ms() })
    {
        if !retire_attempt(&mut attempt, queue, output) {
            adopt_retiring_attempt(service, &mut attempt);
        }
        return -1;
    }
    service.task = OwnedHandle::new(attempt.task.take());
    service.client_ep = OwnedHandle::new(attempt.service_parent.take());
    service.ping_ep = OwnedHandle::new(attempt.ping_parent.take());
    service.retired_exit_code = None;
    // Child endpoints and image remain owned by attempt and close on return.
    A20_OK
}

fn retire_attempt(attempt: &mut SpawnAttempt, queue: Handle, output: Handle) -> bool {
    if attempt.task.raw() == HANDLE_NULL {
        return true;
    }
    let status = unsafe { a20_svcmgr_task_kill(attempt.task.raw(), SIGKILL) };
    if status < 0 {
        log_status(output, b"SVC_MGR: spawn rollback kill failed", status);
        return false;
    }
    let mut code = 0;
    match unsafe { a20_svcmgr_task_wait(attempt.task.raw(), &mut code) } {
        1 => {
            let _ = unsafe { a20_svcmgr_event_cancel(queue, attempt.task.raw()) };
            true
        }
        0 => false,
        status => {
            log_status(output, b"SVC_MGR: spawn rollback wait failed", status);
            false
        }
    }
}

fn adopt_retiring_attempt(service: &mut Service, attempt: &mut SpawnAttempt) {
    service.task = OwnedHandle::new(attempt.task.take());
    service.client_ep = OwnedHandle::new(attempt.service_parent.take());
    service.ping_ep = OwnedHandle::new(attempt.ping_parent.take());
    service.life.retirement_started();
    service.restart_after_retire = false;
    service.retired_exit_code = None;
}

fn poll_retiring(
    index: usize,
    service: &mut Service,
    queue: Handle,
    root: Handle,
    output: Handle,
) {
    if !matches!(
        service.life.state,
        lifecycle::State::Retiring | lifecycle::State::Dead | lifecycle::State::Failed
    ) {
        return;
    }
    if service.task.raw() == HANDLE_NULL {
        retry_confirmed_retirement(index, service, queue, root, output);
        return;
    }
    let mut exit_code = 0;
    match unsafe { a20_svcmgr_task_wait(service.task.raw(), &mut exit_code) } {
        1 => {
            let _ = unsafe { a20_svcmgr_event_cancel(queue, service.task.raw()) };
            let _ = unsafe { a20_svcmgr_event_cancel(queue, service.ping_ep.raw()) };
            if !observe_exit_poll(service, 1, exit_code) {
                return;
            }
            retry_confirmed_retirement(index, service, queue, root, output);
        }
        0 => {
            let status = unsafe { a20_svcmgr_task_kill(service.task.raw(), SIGKILL) };
            if status < 0 {
                log_status(output, b"SVC_MGR: retirement retry kill failed", status);
            }
        }
        status => {
            log_status(output, b"SVC_MGR: retirement poll failed", status);
            let kill = unsafe { a20_svcmgr_task_kill(service.task.raw(), SIGKILL) };
            if kill < 0 {
                log_status(output, b"SVC_MGR: retirement retry kill failed", kill);
            }
        }
    }
}

/// Record a confirmed process exit exactly once. Both the event-queue path
/// and the nonblocking wait-poll path use this production manager transition.
fn observe_confirmed_exit(service: &mut Service, exit_code: i32) -> bool {
    if service.retired_exit_code.is_some() {
        return service.life.state == lifecycle::State::Retiring;
    }
    match service.life.state {
        lifecycle::State::Retiring => {}
        lifecycle::State::Up | lifecycle::State::PendingPing
            if service.task.raw() != HANDLE_NULL =>
        {
            service.life.retirement_started();
            service.restart_after_retire = true;
        }
        _ => return false,
    }
    service.retired_exit_code = Some(exit_code);
    true
}

fn observe_exit_event(service: &mut Service, generation: u32, exit_code: i32) -> bool {
    service.life.current_generation(generation) && observe_confirmed_exit(service, exit_code)
}

fn process_exit_event(
    index: usize,
    service: &mut Service,
    generation: u32,
    exit_code: i32,
    queue: Handle,
    root: Handle,
    output: Handle,
) {
    if !service.life.current_generation(generation) {
        return;
    }
    let task = service.task.raw();
    if task != HANDLE_NULL {
        let _ = unsafe { a20_svcmgr_event_cancel(queue, task) };
    }
    let ping = service.ping_ep.raw();
    if ping != HANDLE_NULL {
        let _ = unsafe { a20_svcmgr_event_cancel(queue, ping) };
    }
    if observe_exit_event(service, generation, exit_code) {
        retry_confirmed_retirement(index, service, queue, root, output);
    }
}

fn observe_exit_poll(service: &mut Service, wait_status: i64, exit_code: i32) -> bool {
    wait_status == 1 && observe_confirmed_exit(service, exit_code)
}

fn take_closed_retirement(service: &mut Service) -> Option<i32> {
    if service.task.raw() == HANDLE_NULL
        && service.client_ep.raw() == HANDLE_NULL
        && service.ping_ep.raw() == HANDLE_NULL
    {
        service.retired_exit_code.take()
    } else {
        None
    }
}

/// Bounded view of the loaded records.  `count` is clamped by the manifest
/// loader, but a raw slice avoids emitting a runtime bounds-panic reference in
/// the freestanding binary.
fn service_slice(services: &mut [Service; MAX_SERVICES], count: usize) -> &mut [Service] {
    let count = if count > MAX_SERVICES { MAX_SERVICES } else { count };
    unsafe { core::slice::from_raw_parts_mut(services.as_mut_ptr(), count) }
}

fn close_handle(handle: &mut Handle) {
    if *handle != HANDLE_NULL {
        unsafe {
            let _ = a20_svcmgr_close(*handle);
        }
        *handle = HANDLE_NULL;
    }
}

fn close_owned(handle: &mut OwnedHandle, output: Handle) {
    let status = handle.close();
    if status < 0 {
        log_status(output, b"SVC_MGR: handle close failed", status);
    }
}

/// Shared completion path for both EXIT events and nonblocking task_wait
/// polling. It consumes the Retiring state once, and only restarts after the
/// task has exited and every handle from that generation has closed.
fn complete_retiring_service(
    index: usize,
    service: &mut Service,
    queue: Handle,
    root: Handle,
    output: Handle,
    exit_code: i32,
) {
    if service.life.state != lifecycle::State::Retiring
        || service.task.raw() != HANDLE_NULL
        || service.client_ep.raw() != HANDLE_NULL
        || service.ping_ep.raw() != HANDLE_NULL
    {
        return;
    }
    let restart = service.restart_after_retire;
    service.restart_after_retire = false;
    let now = unsafe { a20_svcmgr_now_ms() };
    match service.life.complete_retirement(restart, exit_code, now) {
        Some(decision) => apply_exit_decision(
            index,
            service,
            queue,
            root,
            output,
            exit_code,
            decision,
        ),
        None => write(output, b"SVC_MGR: retiring service stopped\n"),
    }
}

/// Retry closing a generation after exit was positively observed. Preserve
/// the exit code across transient close failures so an EXIT event and a later
/// poll cannot lose or double-consume its restart decision.
fn retry_confirmed_retirement(
    index: usize,
    service: &mut Service,
    queue: Handle,
    root: Handle,
    output: Handle,
) {
    // A missing task handle means the process is no longer reachable through
    // this manager. Endpoint cleanup is still retried even if no exit result
    // was retained (for example, shutdown after partial setup), but only an
    // explicit confirmed exit code may consume a restart decision.
    if service.task.raw() != HANDLE_NULL && service.retired_exit_code.is_none() {
        return;
    }
    let exit_code = service.retired_exit_code;
    if exit_code.is_some() {
        close_owned(&mut service.task, output);
    }
    close_owned(&mut service.client_ep, output);
    close_owned(&mut service.ping_ep, output);
    if exit_code.is_some() {
        if let Some(code) = take_closed_retirement(service) {
            complete_retiring_service(index, service, queue, root, output, code);
        }
    }
}

fn cleanup_generation(service: &mut Service, queue: Handle, output: Handle, kill: bool) -> bool {
    if service.task.raw() != HANDLE_NULL {
        if kill {
            let status = unsafe { a20_svcmgr_task_kill(service.task.raw(), SIGKILL) };
            if status < 0 {
                log_status(output, b"SVC_MGR: task kill failed", status);
                // This function is used only by shutdown/rollback. Keep the
                // live task tracked and let the shutdown poll retry; this path
                // must never turn into a health restart.
                service.life.retirement_started();
                service.restart_after_retire = false;
                return false;
            }
            let mut exit_code = 0;
            match unsafe { a20_svcmgr_task_wait(service.task.raw(), &mut exit_code) } {
                1 => {
                    service.retired_exit_code = Some(exit_code);
                    service.life.retirement_started();
                    service.restart_after_retire = false;
                }
                0 => {
                    service.life.retirement_started();
                    service.restart_after_retire = false;
                    return false;
                }
                waited => {
                    log_status(output, b"SVC_MGR: task wait failed", waited);
                    service.life.retirement_started();
                    service.restart_after_retire = false;
                    return false;
                }
            }
        }
        let _ = unsafe { a20_svcmgr_event_cancel(queue, service.task.raw()) };
        close_owned(&mut service.task, output);
    }
    if service.ping_ep.raw() != HANDLE_NULL {
        let _ = unsafe { a20_svcmgr_event_cancel(queue, service.ping_ep.raw()) };
    }
    close_owned(&mut service.client_ep, output);
    close_owned(&mut service.ping_ep, output);
    service.life.state = lifecycle::State::Retiring;
    service.restart_after_retire = false;
    service.task.raw() == HANDLE_NULL
        && service.client_ep.raw() == HANDLE_NULL
        && service.ping_ep.raw() == HANDLE_NULL
}

fn peer_allowed(pc: &PeerCreds, allowed_uid: u32, allowed_gid: u32,
                allowed_caps: u64) -> bool {
    if pc.valid == 0 {
        return false;
    }
    if allowed_uid == ANY_UID {
        return true;
    }
    // Effective uid only; the retired C supervisor used the same rule.
    if pc.euid as u32 == allowed_uid {
        return true;
    }
    if allowed_gid != ANY_GID {
        if pc.egid as u32 == allowed_gid {
            return true;
        }
        let count = core::cmp::min(pc.ngroups as usize, PEER_MAX_GROUPS);
        for i in 0..count {
            if pc.groups[i] == allowed_gid {
                return true;
            }
        }
    }
    allowed_caps != 0 && (pc.cap_effective & allowed_caps) == allowed_caps
}

fn registry_peer_allowed(registry: Handle, def: &Definition) -> bool {
    let mut pc = PeerCreds::default();
    let status = unsafe { a20_svcmgr_peer_creds(registry, &mut pc) };
    if status < 0 || pc.valid == 0 {
        return false;
    }
    peer_allowed(&pc, def.allowed_uid, def.allowed_gid, def.allowed_caps)
}

fn registry_drain(
    registry: Handle,
    services: &[Service],
    output: Handle,
    _replies: &mut ReplyQueue,
) {
    // Bound work per event-loop turn; the request channel provides the
    // backpressure when the manager falls behind.
    let mut processed = 0usize;
    while processed < 8 {
        let mut bytes = [0u8; 64];
        let mut handles = [HANDLE_NULL; 2];
        let mut length = 0u32;
        let mut handle_count = 0u32;
        let status = unsafe {
            a20_svcmgr_registry_recv(
                registry,
                bytes.as_mut_ptr(),
                bytes.len() as u32,
                &mut length,
                handles.as_mut_ptr(),
                handles.len() as u32,
                &mut handle_count,
            )
        };
        if status == -18 {
            break;
        } // A20_ERR_WOULD_BLOCK
        if status < 0 {
            log_status(output, b"SVC_MGR: registry receive failed", status);
            break;
        }
        processed += 1;
        let count = handle_count.min(handles.len() as u32) as usize;
        let op = if length >= 4 {
            u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]])
        } else {
            0
        };
        let direct = op == REG_OP_LOOKUP_DIRECT
            && count >= 1
            && handles[0] != HANDLE_NULL;
        let mint = op == REG_OP_MINT_DIRECT
            && length >= 16
            && count >= 1
            && handles[0] != HANDLE_NULL;
        if !direct && !mint {
            for handle in handles.iter_mut().take(count) {
                close_handle(handle);
            }
            continue;
        }
        let reply_ep = handles[0];
        for handle in handles.iter_mut().take(count).skip(1) {
            close_handle(handle);
        }

        let mut reply_status: i64 = -1;
        let mut service_ep = HANDLE_NULL;
        let mut has_service = 0u32;
        if mint {
            let rights = u32::from_le_bytes([bytes[4], bytes[5], bytes[6], bytes[7]]);
            let op_budget = u32::from_le_bytes([bytes[8], bytes[9], bytes[10], bytes[11]]);
            let ttl_ms = u32::from_le_bytes([bytes[12], bytes[13], bytes[14], bytes[15]]);
            let name_len = (length - 16).min(31) as usize;
            let name = &bytes[16..16 + name_len];
            if let Some(service) = services.iter().find(|service| {
                service.def.linux_abi == 0
                    && service.life.state == lifecycle::State::Up
                    && name_matches(name, &service.def.name)
            }) {
                if registry_peer_allowed(registry, &service.def) {
                    let mut minted = HANDLE_NULL;
                    let mut mint_rights = 0u32;
                    let status = unsafe {
                        a20_svcmgr_mint_handle(
                            service.client_ep.raw(),
                            rights,
                            op_budget,
                            ttl_ms,
                            &mut minted,
                            &mut mint_rights,
                        )
                    };
                    reply_status = status;
                    if status == 0 && minted != HANDLE_NULL {
                        service_ep = minted;
                        has_service = 1;
                    }
                    let sent = unsafe {
                        a20_svcmgr_registry_reply_rights_to(
                            reply_ep,
                            reply_status,
                            service_ep,
                            has_service,
                            mint_rights,
                        )
                    };
                    if sent < 0 {
                        log_status(output, b"SVC_MGR: registry reply failed", sent);
                    }
                    if has_service != 0 {
                        let mut owned = service_ep;
                        close_handle(&mut owned);
                    }
                    let mut reply_handle = reply_ep;
                    close_handle(&mut reply_handle);
                    continue;
                } else {
                    reply_status = -7; // A20_ERR_ACCESS
                }
            }
            let sent = unsafe {
                a20_svcmgr_registry_reply_rights_to(reply_ep, reply_status,
                                                    service_ep, has_service, 0)
            };
            if sent < 0 {
                log_status(output, b"SVC_MGR: registry reply failed", sent);
            }
            if has_service != 0 {
                let mut minted = service_ep;
                close_handle(&mut minted);
            }
            let mut reply_handle = reply_ep;
            close_handle(&mut reply_handle);
            continue;
        }

        let name_len = (length - 4).min(31) as usize;
        let name = &bytes[4..4 + name_len];
        if let Some(service) = services.iter().find(|service| {
            service.def.linux_abi == 0
                && service.life.state == lifecycle::State::Up
                && name_matches(name, &service.def.name)
        }) {
            if registry_peer_allowed(registry, &service.def) {
                reply_status = 0;
                service_ep = service.client_ep.raw();
                has_service = 1;
            } else {
                reply_status = -7; // A20_ERR_ACCESS
            }
        }
        let sent = unsafe {
            a20_svcmgr_registry_reply_to(reply_ep, reply_status, service_ep,
                                         has_service)
        };
        if sent < 0 {
            log_status(output, b"SVC_MGR: registry reply failed", sent);
        }
        let mut reply_handle = reply_ep;
        close_handle(&mut reply_handle);
    }
}

fn send_registry_reply(registry: Handle, reply: PendingReply, services: &[Service]) -> i64 {
    let (status, endpoint, has_endpoint) = if reply.status == 0 {
        match services.get(reply.service_index as usize) {
            Some(service)
                if service.life.state == lifecycle::State::Up
                    && service.life.current_generation(reply.generation) =>
            {
                (0, service.client_ep.raw(), 1)
            }
            _ => (-1, HANDLE_NULL, 0),
        }
    } else {
        (reply.status, HANDLE_NULL, 0)
    };
    unsafe { a20_svcmgr_registry_reply(registry, status, endpoint, has_endpoint) }
}

fn flush_registry_replies(
    registry: Handle,
    services: &[Service],
    output: Handle,
    replies: &mut ReplyQueue,
) {
    while let Some(reply) = replies.front() {
        let status = send_registry_reply(registry, reply, services);
        if status == WOULD_BLOCK {
            return;
        }
        replies.pop();
        if status < 0 {
            log_status(output, b"SVC_MGR: deferred registry reply failed", status);
        }
    }
}

fn name_matches(request: &[u8], registered: &[u8]) -> bool {
    let request_len = request
        .iter()
        .position(|b| *b == 0)
        .unwrap_or(request.len());
    let registered_len = registered
        .iter()
        .position(|b| *b == 0)
        .unwrap_or(registered.len());
    request_len == registered_len
        && request[..request_len]
            .iter()
            .zip(registered[..registered_len].iter())
            .all(|(left, right)| left == right)
}

fn send_ping(service: &mut Service, now: u64, output: Handle) {
    if service.def.linux_abi != 0 || service.def.ping_kind == PING_NONE {
        return;
    }
    if service.life.ping_expired(now) {
        write(output, b"SVC_MGR: health ping timeout name=");
        write_name(output, &service.def.name);
        write(output, b"\n");
        let status = unsafe { a20_svcmgr_task_kill(service.task.raw(), SIGKILL) };
        if status < 0 {
            log_status(output, b"SVC_MGR: SIGKILL failed", status);
        }
        // Track the generation before waiting for EXITED. The queue can miss
        // or delay that event, so the normal wait-poll path must be able to
        // finish this same retirement and apply restart policy exactly once.
        service.life.retirement_started();
        service.restart_after_retire = true;
        return;
    }
    if !service.life.ping_due(now) {
        return;
    }

    let kind = if service.def.ping_kind == PING_TIME {
        idl::RTCD_REQ_TIME as u16
    } else {
        idl::SVCMGR_REQ_ECHO as u16
    };
    let frame = idl::envelope_encode(&idl::ENVELOPE {
        version: idl::A20_SERVICES_IDL_VERSION,
        r#type: kind,
        size: idl::ENVELOPE_WIRE_SIZE as u32,
    });
    let status = unsafe {
        a20_svcmgr_channel_send(service.ping_ep.raw(), frame.as_ptr(), frame.len() as u32)
    };
    if status >= 0 {
        service.life.ping_sent(now);
    } else {
        // Health channels are advisory just like in the C manager. A full or
        // closed peer endpoint leaves the service Up so its EXIT watch remains
        // authoritative; the C implementation silently retries on a later
        // turn rather than logging every expected peer-close race.
    }
}

fn apply_exit_decision(
    index: usize,
    service: &mut Service,
    queue: Handle,
    root: Handle,
    output: Handle,
    exit_code: i32,
    decision: lifecycle::ExitDecision,
) {
    match decision {
        lifecycle::ExitDecision::CleanExit => {
            log_named(output, b"SVC_MGR: service completed name=", service);
            close_owned(&mut service.client_ep, output);
            close_owned(&mut service.ping_ep, output);
            close_owned(&mut service.task, output);
        }
        lifecycle::ExitDecision::RetireBudget => {
            log_named(
                output,
                b"SVC_MGR: FLAP budget exceeded, service marked failed name=",
                service,
            );
            close_owned(&mut service.client_ep, output);
            close_owned(&mut service.ping_ep, output);
            close_owned(&mut service.task, output);
        }
        lifecycle::ExitDecision::Restart => {
            write(output, b"SVC_MGR: crash detected name=");
            write_name(output, &service.def.name);
            write(output, b" exit_code=");
            if exit_code < 0 {
                write(output, b"-");
            }
            write_u64(output, exit_code.unsigned_abs() as u64);
            write(output, b"\n");
            close_owned(&mut service.client_ep, output);
            close_owned(&mut service.ping_ep, output);
            close_owned(&mut service.task, output);
            if service.client_ep.raw() != HANDLE_NULL
                || service.ping_ep.raw() != HANDLE_NULL
                || service.task.raw() != HANDLE_NULL
            {
                service.life.state = lifecycle::State::Failed;
                write(
                    output,
                    b"SVC_MGR: old generation handles not fully closed; restart withheld\n",
                );
                return;
            }
            unsafe {
                let _ = a20_svcmgr_sleep_ms(BACKOFF_MS);
            }
            let spawned = spawn_one(service, root, output, queue);
            if spawned < 0 {
                service.life.state = lifecycle::State::Failed;
                log_named(output, b"SVC_MGR: respawn failed name=", service);
                log_status(output, b"SVC_MGR: respawn status", spawned);
                return;
            }
            // spawn_one registers both watches before exposing the new UP
            // state. If either watch fails it kills, waits, and closes.
            write(output, b"SVC_MGR: healed name=");
            write_name(output, &service.def.name);
            write(output, b" restarts=");
            write_u64(output, service.life.restarts as u64);
            write(output, b"\n");
        }
    }
    let _ = (index, queue);
}

fn manager_main(authd_only: bool) -> c_int {
    let mut output = HANDLE_NULL;
    let mut root = HANDLE_NULL;
    let started = unsafe { a20_svcmgr_startup(&mut output, &mut root) };
    if started < 0 || output == HANDLE_NULL {
        return 90;
    }

    /* The server world starts the supervisor only to own authd; it has no
     * Native registry consumer, and claiming the global endpoint would be a
     * pointless failure point. */
    let registry = if authd_only {
        HANDLE_NULL
    } else {
        let claimed = unsafe { a20_svcmgr_registry_claim() };
        if claimed < 0 {
            write(output, b"SVC_MGR: FAIL registry claim\n");
            return EXIT_FAIL;
        }
        claimed as Handle
    };
    let mut queue = HANDLE_NULL;
    let queue_result = unsafe { a20_svcmgr_event_queue_create(&mut queue) };
    if queue_result < 0 {
        log_status(output, b"SVC_MGR: event queue create failed", queue_result);
        let _ = unsafe { a20_svcmgr_close(registry) };
        return EXIT_FAIL;
    }
    if registry != HANDLE_NULL {
        let watch_registry = unsafe {
            a20_svcmgr_event_watch(queue, registry, 1u64 << EVENT_MESSAGE_READY, REGISTRY_TAG)
        };
        if watch_registry < 0 {
            log_status(output, b"SVC_MGR: registry watch failed", watch_registry);
            let _ = unsafe { a20_svcmgr_close(queue) };
            let _ = unsafe { a20_svcmgr_close(registry) };
            return EXIT_FAIL;
        }
    }

    let (block_config, config_status) = load_ufsd_block_config();
    if config_status < 0 {
        log_status(output, b"SVC_MGR: ufsd block config failed", config_status);
    }
    write(output, b"SVC_MGR: ufsd blk=");
    write_u64(output, block_config.index as u64);
    write(
        output,
        if block_config.from_cmdline {
            b" (cmdline)\n"
        } else {
            b" (default)\n"
        },
    );

    let mut definitions = [Definition::empty(); MAX_SERVICES];
    let mut count = 0u32;
    let mut err = [0u8; 192];
    let manifest_status = unsafe {
        a20_svcmgr_manifest_load(
            definitions.as_mut_ptr(),
            MAX_SERVICES as u32,
            block_config.index,
            &mut count,
            err.as_mut_ptr(),
            err.len() as u32,
        )
    };
    if manifest_status < 0 || count == 0 {
        write(output, b"SVC_MGR: FAIL manifest: ");
        let err_len = err.iter().position(|byte| *byte == 0).unwrap_or(err.len());
        write(output, &err[..err_len]);
        write(output, b"\n");
        let _ = unsafe { a20_svcmgr_close(queue) };
        let _ = unsafe { a20_svcmgr_close(registry) };
        return EXIT_FAIL;
    }
    let count = (count as usize).min(MAX_SERVICES);
    let mut services: [Service; MAX_SERVICES] =
        core::array::from_fn(|i| Service::new(Definition::empty(), i as u8));
    for (service, definition) in services.iter_mut().zip(definitions.iter()) {
        service.def = *definition;
    }
    write(output, b"SVC_MGR: manifest services=");
    write_u64(output, count as u64);
    write(output, b"\n");

    let mut started_count = 0u32;
    for service in services.iter_mut().take(count) {
        if authd_only && service.def.linux_abi == 0 {
            service.life.state = lifecycle::State::Dead;
            continue;
        }
        let spawned = spawn_one(service, root, output, queue);
        if spawned < 0 {
            log_named(output, b"SVC_MGR: FAIL spawn name=", service);
            log_status(output, b"SVC_MGR: spawn status", spawned);
            shutdown(service_slice(&mut services, count), queue, registry, output, root);
            return EXIT_FAIL;
        }
        started_count += 1;
    }
    if started_count == 0 {
        write(output, b"SVC_MGR: FAIL no services selected\n");
        shutdown(service_slice(&mut services, count), queue, registry, output, root);
        return EXIT_FAIL;
    }
    write(output, b"SVC_MGR: ready services=");
    write_u64(output, started_count as u64);
    write(output, b"\n");

    let mut pending_replies = ReplyQueue::new();
    loop {
        let mut event = Event {
            user_data: 0,
            data0: 0,
        };
        let wait = unsafe { a20_svcmgr_event_wait(queue, 1_000_000_000, &mut event) };
        if wait < 0 {
            log_status(output, b"SVC_MGR: event wait failed", wait);
            shutdown(service_slice(&mut services, count), queue, registry, output, root);
            return EXIT_FAIL;
        }
        if wait == 1 {
            if event.user_data == REGISTRY_TAG {
                // The channel is drained below even on timeout, because the
                // event queue may coalesce readiness notifications.
            } else {
                match lifecycle::decode_tag(event.user_data) {
                    lifecycle::EventTag::Exit { index, generation } => {
                        let idx = index as usize;
                        if idx < count {
                            if let Some(service) = services.get_mut(idx) {
                                process_exit_event(
                                    idx,
                                    service,
                                    generation,
                                    event.data0 as i32,
                                    queue,
                                    root,
                                    output,
                                );
                            }
                        }
                    }
                    lifecycle::EventTag::Pong { index, generation } => {
                        let idx = index as usize;
                        if idx < count {
                            if let Some(service) = services.get_mut(idx) {
                                if service.life.current_generation(generation)
                                    && service.life.state == lifecycle::State::PendingPing
                                {
                                    let mut bytes = [0u8; 64];
                                    let mut length = 0u32;
                                    let mut count_handles = 0u32;
                                    let status = unsafe {
                                        a20_svcmgr_registry_recv(
                                            service.ping_ep.raw(),
                                            bytes.as_mut_ptr(),
                                            bytes.len() as u32,
                                            &mut length,
                                            core::ptr::null_mut(),
                                            0,
                                            &mut count_handles,
                                        )
                                    };
                                    if status >= 0 {
                                        service.life.pong(unsafe { a20_svcmgr_now_ms() });
                                    }
                                }
                            }
                        }
                    }
                    lifecycle::EventTag::Other => {}
                }
            }
        }

        if registry != HANDLE_NULL {
            let active = service_slice(&mut services, count);
            flush_registry_replies(registry, active, output, &mut pending_replies);
            let active = service_slice(&mut services, count);
            registry_drain(registry, active, output, &mut pending_replies);
        }
        let now = unsafe { a20_svcmgr_now_ms() };
        for (index, service) in service_slice(&mut services, count).iter_mut().enumerate() {
            poll_retiring(index, service, queue, root, output);
            send_ping(service, now, output);
        }
    }
}

fn shutdown(
    services: &mut [Service],
    queue: Handle,
    registry: Handle,
    output: Handle,
    root: Handle,
) {
    for service in services.iter_mut() {
        let _ = cleanup_generation(service, queue, output, true);
    }
    // Keep ownership of every still-live task while polling; never return and
    // silently drop the only handle that can supervise or retire it.
    while services.iter().any(|service| {
        service.task.raw() != HANDLE_NULL
            || service.client_ep.raw() != HANDLE_NULL
            || service.ping_ep.raw() != HANDLE_NULL
            || service.retired_exit_code.is_some()
    }) {
        for (index, service) in services.iter_mut().enumerate() {
            poll_retiring(index, service, queue, root, output);
        }
        unsafe {
            let _ = a20_svcmgr_sleep_ms(100);
        }
    }
    let _ = unsafe { a20_svcmgr_close(queue) };
    let _ = unsafe { a20_svcmgr_close(registry) };
}

#[cfg(not(test))]
fn arg_eq(ptr: *const u8, expected: &[u8]) -> bool {
    let mut i = 0usize;
    loop {
        let byte = unsafe { *ptr.add(i) };
        if byte == 0 {
            return i == expected.len();
        }
        if i >= expected.len() || expected[i] != byte {
            return false;
        }
        i += 1;
    }
}

#[no_mangle]
#[cfg(not(test))]
pub extern "C" fn main(argc: c_int, argv: *const *const u8, _envp: *const *const u8) -> c_int {
    let mut authd_only = false;
    if argc > 1 && !argv.is_null() {
        let first = unsafe { *argv.add(1) };
        if !first.is_null() {
            authd_only = arg_eq(first, b"--authd-only");
        }
    }
    manager_main(authd_only)
}

#[panic_handler]
#[cfg(not(test))]
fn panic(_info: &PanicInfo) -> ! {
    unsafe { a20_svcmgr_panic_exit(127) }
}

#[cfg(test)]
mod manager_tests {
    use super::*;
    use std::sync::atomic::{AtomicI32, AtomicU32, AtomicU64, Ordering};
    use std::sync::Mutex;

    static TEST_LOCK: Mutex<()> = Mutex::new(());
    static CLOSE_FAIL_HANDLE: AtomicU32 = AtomicU32::new(HANDLE_NULL);
    static CLOSE_FAIL_COUNT: AtomicU32 = AtomicU32::new(0);
    static WAIT_STATUS: AtomicI32 = AtomicI32::new(1);
    static WAIT_EXIT: AtomicI32 = AtomicI32::new(42);
    static NOW_MS: AtomicU64 = AtomicU64::new(2_000);
    static NEXT_HANDLE: AtomicU32 = AtomicU32::new(100);
    static SPAWN_COUNT: AtomicU32 = AtomicU32::new(0);
    static LAST_SPAWN_MAX_HANDLES: AtomicU32 = AtomicU32::new(0);
    static LAST_SPAWN_MAX_MEMORY_MB: AtomicU32 = AtomicU32::new(0);
    static LAST_SPAWN_MAX_NPROC: AtomicU32 = AtomicU32::new(0);
    static LAST_SPAWN_MAX_VMO_PAGES: AtomicU32 = AtomicU32::new(0);
    static LAST_SPAWN_CPU_QUOTA_US: AtomicU32 = AtomicU32::new(0);
    static LAST_SPAWN_CPU_PERIOD_US: AtomicU32 = AtomicU32::new(0);
    static KILL_COUNT: AtomicU32 = AtomicU32::new(0);
    static CLOSE_COUNT: AtomicU32 = AtomicU32::new(0);
    static WATCH_CALL_COUNT: AtomicU32 = AtomicU32::new(0);
    static WATCH_FAIL_CALL: AtomicU32 = AtomicU32::new(0);
    static REGISTRY_RECV_COUNT: AtomicU32 = AtomicU32::new(0);
    static REGISTRY_REPLY_STATUS: AtomicI32 = AtomicI32::new(0);
    static REGISTRY_REPLY_LOG: Mutex<std::vec::Vec<i32>> = Mutex::new(std::vec::Vec::new());
    static EXIT_AFTER_SLEEP: AtomicI32 = AtomicI32::new(0);

    #[test]
    fn manifest_handle_quota_is_forwarded_to_spawn() {
        let _guard = TEST_LOCK.lock().unwrap();
        reset_stubs();
        let mut service = service();
        service.def.max_handles = 64;
        service.def.max_memory_mb = 128;
        service.def.max_nproc = 32;
        service.def.max_vmo_pages = 256;
        service.def.cpu_quota_us = 50000;
        service.def.cpu_period_us = 100000;
        assert_eq!(spawn_one(&mut service, 2, 3, 4), 0);
        assert_eq!(LAST_SPAWN_MAX_HANDLES.load(Ordering::SeqCst), 64);
        assert_eq!(LAST_SPAWN_MAX_MEMORY_MB.load(Ordering::SeqCst), 128);
        assert_eq!(LAST_SPAWN_MAX_NPROC.load(Ordering::SeqCst), 32);
        assert_eq!(LAST_SPAWN_MAX_VMO_PAGES.load(Ordering::SeqCst), 256);
        assert_eq!(LAST_SPAWN_CPU_QUOTA_US.load(Ordering::SeqCst), 50000);
        assert_eq!(LAST_SPAWN_CPU_PERIOD_US.load(Ordering::SeqCst), 100000);
        assert_eq!(SPAWN_COUNT.load(Ordering::SeqCst), 1);
        assert_ne!(service.task.raw(), HANDLE_NULL);
        assert_ne!(service.client_ep.raw(), HANDLE_NULL);
        assert_ne!(service.ping_ep.raw(), HANDLE_NULL);
        // Release owned handles before the next test resets the mock state.
        let _ = service.task.take();
        let _ = service.client_ep.take();
        let _ = service.ping_ep.take();
    }

    #[test]
    fn manifest_args_are_split_in_place_without_allocation() {
        let mut def = Definition::empty();
        def.name[..6].copy_from_slice(b"ufsd\0\0");
        def.path[..8].copy_from_slice(b"/bin/u\0\0");
        def.args[..13].copy_from_slice(b"/ufs 2 fat\0\0\0");
        let original = def.args;
        let mut args_buf = def.args;
        let mut argv = [core::ptr::null::<c_char>(); 10];
        assert_eq!(
            build_argv(def.path.as_ptr().cast(), &mut args_buf, &mut argv),
            4
        );
        assert_eq!(def.args, original);
        let arg = |index: usize| {
            let mut out = std::vec::Vec::new();
            let mut cursor = argv[index].cast::<u8>();
            loop {
                let byte = unsafe { *cursor };
                if byte == 0 {
                    break;
                }
                out.push(byte);
                cursor = unsafe { cursor.add(1) };
            }
            out
        };
        assert_eq!(arg(0), b"/bin/u");
        assert_eq!(arg(1), b"/ufs");
        assert_eq!(arg(2), b"2");
        assert_eq!(arg(3), b"fat");
        assert!(argv[4].is_null());
    }

    #[test]
    fn ufsd_block_parser_accepts_bounded_values_with_ascii_whitespace() {
        for index in 1..=MAX_UFSD_BLOCK {
            let mut line = std::vec::Vec::from(&b"root=x\ta20.ufsd_blk="[..]);
            line.extend_from_slice(index.to_string().as_bytes());
            line.extend_from_slice(b"\nquiet");
            assert_eq!(
                parse_ufsd_block_config(&line),
                UfsdBlockConfig { index, from_cmdline: true },
            );
        }
    }

    #[test]
    fn ufsd_block_parser_keeps_default_for_invalid_or_overflow_values() {
        for line in [
            &b"a20.ufsd_blk="[..],
            &b"a20.ufsd_blk=0"[..],
            &b"a20.ufsd_blk=16"[..],
            &b"a20.ufsd_blk=garbage"[..],
            &b"a20.ufsd_blk=12junk"[..],
            &b"a20.ufsd_blk=1,2"[..],
            &b"a20.ufsd_blk=4294967297"[..],
            &b"a20.ufsd_blk=4294967305"[..],
            &b"a20.ufsd_blk=18446744073709551617"[..],
            &b"a20.ufsd_blk=999999999999999999999999999999999999999999"[..],
        ] {
            assert_eq!(
                parse_ufsd_block_config(line),
                UfsdBlockConfig { index: DEFAULT_UFSD_BLOCK, from_cmdline: false },
                "invalid command line {line:?}",
            );
        }
    }

    #[test]
    fn ufsd_block_parser_ignores_invalid_duplicates_and_uses_last_valid_value() {
        assert_eq!(
            parse_ufsd_block_config(b"a20.ufsd_blk=5 a20.ufsd_blk=4294967305"),
            UfsdBlockConfig { index: 5, from_cmdline: true },
        );
        assert_eq!(
            parse_ufsd_block_config(b"a20.ufsd_blk=5\ta20.ufsd_blk=9"),
            UfsdBlockConfig { index: 9, from_cmdline: true },
        );
    }

    fn reset_stubs() {
        CLOSE_FAIL_HANDLE.store(HANDLE_NULL, Ordering::SeqCst);
        CLOSE_FAIL_COUNT.store(0, Ordering::SeqCst);
        WAIT_STATUS.store(1, Ordering::SeqCst);
        WAIT_EXIT.store(42, Ordering::SeqCst);
        NOW_MS.store(2_000, Ordering::SeqCst);
        NEXT_HANDLE.store(100, Ordering::SeqCst);
        SPAWN_COUNT.store(0, Ordering::SeqCst);
        LAST_SPAWN_MAX_HANDLES.store(0, Ordering::SeqCst);
        LAST_SPAWN_MAX_MEMORY_MB.store(0, Ordering::SeqCst);
        LAST_SPAWN_MAX_NPROC.store(0, Ordering::SeqCst);
        LAST_SPAWN_MAX_VMO_PAGES.store(0, Ordering::SeqCst);
        LAST_SPAWN_CPU_QUOTA_US.store(0, Ordering::SeqCst);
        LAST_SPAWN_CPU_PERIOD_US.store(0, Ordering::SeqCst);
        KILL_COUNT.store(0, Ordering::SeqCst);
        CLOSE_COUNT.store(0, Ordering::SeqCst);
        WATCH_CALL_COUNT.store(0, Ordering::SeqCst);
        WATCH_FAIL_CALL.store(0, Ordering::SeqCst);
        REGISTRY_RECV_COUNT.store(0, Ordering::SeqCst);
        REGISTRY_REPLY_STATUS.store(0, Ordering::SeqCst);
        REGISTRY_REPLY_LOG.lock().unwrap().clear();
        EXIT_AFTER_SLEEP.store(0, Ordering::SeqCst);
    }

    fn fail_close_once(handle: Handle) {
        CLOSE_FAIL_HANDLE.store(handle, Ordering::SeqCst);
        CLOSE_FAIL_COUNT.store(1, Ordering::SeqCst);
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_close(handle: Handle) -> i64 {
        CLOSE_COUNT.fetch_add(1, Ordering::SeqCst);
        if CLOSE_FAIL_HANDLE.load(Ordering::SeqCst) == handle
            && CLOSE_FAIL_COUNT
                .fetch_update(Ordering::SeqCst, Ordering::SeqCst, |n| n.checked_sub(1))
                .is_ok()
        {
            -5
        } else {
            0
        }
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_write(_output: Handle, _bytes: *const u8, _length: u32) {}

    #[no_mangle]
    extern "C" fn a20_svcmgr_now_ms() -> u64 {
        NOW_MS.load(Ordering::SeqCst)
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_event_cancel(_queue: Handle, _target: Handle) -> i64 {
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_task_wait(_task: Handle, out_exit_code: *mut i32) -> i64 {
        unsafe { *out_exit_code = WAIT_EXIT.load(Ordering::SeqCst) };
        WAIT_STATUS.load(Ordering::SeqCst) as i64
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_task_kill(_task: Handle, signal: u32) -> i64 {
        assert_eq!(signal, SIGKILL);
        KILL_COUNT.fetch_add(1, Ordering::SeqCst);
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_sleep_ms(_milliseconds: u64) -> i64 {
        if EXIT_AFTER_SLEEP.swap(0, Ordering::SeqCst) != 0 {
            WAIT_STATUS.store(1, Ordering::SeqCst);
        }
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_channel_send(
        _endpoint: Handle,
        _bytes: *const u8,
        _length: u32,
    ) -> i64 {
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_channel_create(out_endpoints: *mut Handle) -> i64 {
        let first = NEXT_HANDLE.fetch_add(1, Ordering::SeqCst);
        unsafe {
            *out_endpoints = first;
            *out_endpoints.add(1) = first + 1;
        }
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_path_open(_path: *const c_char, out_image: *mut Handle) -> i64 {
        unsafe { *out_image = NEXT_HANDLE.fetch_add(1, Ordering::SeqCst) };
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_task_spawn(
        _image: Handle,
        _root: Handle,
        _argv: *const *const c_char,
        _argc: u32,
        _service_child: Handle,
        _service_slot: u32,
        _ping_child: Handle,
        _ping_slot: u32,
        _stdout_handle: Handle,
        _uid: u32,
        _gid: u32,
        _caps: u64,
        max_handles: u32,
        max_memory_mb: u32,
        max_nproc: u32,
        max_vmo_pages: u32,
        cpu_quota_us: u32,
        cpu_period_us: u32,
        out_task: *mut Handle,
    ) -> i64 {
        LAST_SPAWN_MAX_HANDLES.store(max_handles, Ordering::SeqCst);
        LAST_SPAWN_MAX_MEMORY_MB.store(max_memory_mb, Ordering::SeqCst);
        LAST_SPAWN_MAX_NPROC.store(max_nproc, Ordering::SeqCst);
        LAST_SPAWN_MAX_VMO_PAGES.store(max_vmo_pages, Ordering::SeqCst);
        LAST_SPAWN_CPU_QUOTA_US.store(cpu_quota_us, Ordering::SeqCst);
        LAST_SPAWN_CPU_PERIOD_US.store(cpu_period_us, Ordering::SeqCst);
        unsafe { *out_task = NEXT_HANDLE.fetch_add(1, Ordering::SeqCst) };
        SPAWN_COUNT.fetch_add(1, Ordering::SeqCst);
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_peer_creds(_endpoint: Handle,
                                        out: *mut PeerCreds) -> i64 {
        unsafe {
            *out = PeerCreds { valid: 1, pid: 100, uid: 0, euid: 0, gid: 0,
                               egid: 0, ..Default::default() };
        }
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_event_watch(
        _queue: Handle,
        _target: Handle,
        _mask: u64,
        _user_data: u64,
    ) -> i64 {
        let call = WATCH_CALL_COUNT.fetch_add(1, Ordering::SeqCst) + 1;
        if call == WATCH_FAIL_CALL.load(Ordering::SeqCst) {
            -5
        } else {
            0
        }
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_registry_claim() -> i64 {
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_event_queue_create(out_queue: *mut Handle) -> i64 {
        unsafe { *out_queue = NEXT_HANDLE.fetch_add(1, Ordering::SeqCst) };
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_event_wait(
        _queue: Handle,
        _timeout_ns: u64,
        _out_event: *mut Event,
    ) -> i64 {
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_startup(out_stdout: *mut Handle, out_root: *mut Handle) -> i64 {
        unsafe {
            *out_stdout = 1;
            *out_root = 2;
        }
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_registry_recv(
        _endpoint: Handle,
        _bytes: *mut u8,
        _capacity: u32,
        out_length: *mut u32,
        _handles: *mut Handle,
        _handle_capacity: u32,
        out_handle_count: *mut u32,
    ) -> i64 {
        REGISTRY_RECV_COUNT.fetch_add(1, Ordering::SeqCst);
        unsafe {
            *out_length = 0;
            *out_handle_count = 0;
        }
        WOULD_BLOCK
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_registry_reply(
        _endpoint: Handle,
        status: i64,
        _service_endpoint: Handle,
        _has_endpoint: u32,
    ) -> i64 {
        REGISTRY_REPLY_LOG.lock().unwrap().push(status as i32);
        REGISTRY_REPLY_STATUS.load(Ordering::SeqCst) as i64
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_registry_reply_to(
        _reply_endpoint: Handle,
        status: i64,
        _service_endpoint: Handle,
        _has_endpoint: u32,
    ) -> i64 {
        REGISTRY_REPLY_LOG.lock().unwrap().push(status as i32);
        REGISTRY_REPLY_STATUS.load(Ordering::SeqCst) as i64
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_read_cmdline(
        _out_bytes: *mut u8,
        _capacity: u32,
        out_length: *mut u32,
    ) -> i64 {
        unsafe { *out_length = 0 };
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_manifest_load(
        _entries: *mut Definition,
        _capacity: u32,
        _ufsd_blk: u32,
        out_count: *mut u32,
        _err: *mut u8,
        _err_cap: u32,
    ) -> i64 {
        unsafe { *out_count = 0 };
        0
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_mint_handle(
        _source: Handle,
        _rights: u32,
        _op_budget: u32,
        _ttl_ms: u32,
        out_minted: *mut Handle,
        out_rights: *mut u32,
    ) -> i64 {
        unsafe {
            *out_minted = HANDLE_NULL;
            *out_rights = 0;
        }
        -1
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_registry_reply_rights_to(
        reply_endpoint: Handle,
        status: i64,
        service_endpoint: Handle,
        has_endpoint: u32,
        _transfer_rights: u32,
    ) -> i64 {
        a20_svcmgr_registry_reply_to(reply_endpoint, status, service_endpoint,
                                     has_endpoint)
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_spawn_linux(
        _path: *const c_char,
        _root: Handle,
        out_task: *mut Handle,
    ) -> i64 {
        unsafe { *out_task = HANDLE_NULL };
        -1
    }

    #[no_mangle]
    extern "C" fn a20_svcmgr_panic_exit(_code: i32) -> ! {
        panic!("unexpected panic exit in manager test")
    }

    fn service() -> Service {
        let mut def = Definition::empty();
        def.name[..6].copy_from_slice(b"echod\0");
        def.path[..11].copy_from_slice(b"/bin/echod\0");
        def.endpoint_slot = 1;
        def.ping_kind = PING_ECHO;
        def.allowed_gid = ANY_GID;
        Service::new(def, 0)
    }

    #[test]
    fn manager_exit_event_and_wait_poll_share_one_shot_transition() {
        let mut from_event = service();
        assert!(from_event.life.spawned(1, 10));
        from_event.task = OwnedHandle::new(7);
        assert!(observe_exit_event(&mut from_event, 1, 42));
        assert_eq!(from_event.life.state, lifecycle::State::Retiring);
        assert!(from_event.restart_after_retire);
        assert_eq!(from_event.retired_exit_code, Some(42));
        // Duplicate and stale events cannot replace the completion or spend a
        // second restart decision.
        assert!(observe_exit_event(&mut from_event, 1, 99));
        assert_eq!(from_event.retired_exit_code, Some(42));
        assert!(!observe_exit_event(&mut from_event, 0, 99));
        from_event.task = OwnedHandle::none();
        let code = take_closed_retirement(&mut from_event).unwrap();
        assert_eq!(
            from_event.life.complete_retirement(true, code, 11),
            Some(lifecycle::ExitDecision::Restart)
        );
        assert_eq!(from_event.life.window_restarts, 1);
        assert_eq!(take_closed_retirement(&mut from_event), None);

        let mut from_poll = service();
        assert!(from_poll.life.spawned(1, 10));
        from_poll.task = OwnedHandle::new(8);
        assert!(!observe_exit_poll(&mut from_poll, 0, 42));
        assert_eq!(from_poll.life.state, lifecycle::State::Up);
        assert!(observe_exit_poll(&mut from_poll, 1, 42));
        from_poll.task = OwnedHandle::none();
        assert_eq!(take_closed_retirement(&mut from_poll), Some(42));
        assert_eq!(
            from_poll.life.complete_retirement(true, 42, 11),
            Some(lifecycle::ExitDecision::Restart)
        );
    }

    #[test]
    fn ping_timeout_poll_and_close_retry_restart_through_manager() {
        let _guard = TEST_LOCK.lock().unwrap();
        reset_stubs();
        let mut service = service();
        assert!(service.life.spawned(1, 10));
        service.task = OwnedHandle::new(10);
        service.client_ep = OwnedHandle::new(11);
        service.ping_ep = OwnedHandle::new(12);
        service.life.ping_sent(10);
        fail_close_once(11);

        send_ping(&mut service, 2_000, 1);
        assert_eq!(KILL_COUNT.load(Ordering::SeqCst), 1);
        assert_eq!(service.life.state, lifecycle::State::Retiring);
        assert!(service.restart_after_retire);

        // The actual manager poll confirms exit, closes what it can, and
        // retains the code + failed endpoint for the next poll.
        poll_retiring(1, &mut service, 2, 3, 1);
        assert_eq!(service.task.raw(), HANDLE_NULL);
        assert_eq!(service.client_ep.raw(), 11);
        assert_eq!(service.retired_exit_code, Some(42));
        assert_eq!(SPAWN_COUNT.load(Ordering::SeqCst), 0);

        // A later poll retries the close and consumes the health restart once.
        poll_retiring(1, &mut service, 2, 3, 1);
        assert_eq!(service.life.state, lifecycle::State::Up);
        assert_eq!(service.life.generation, 2);
        assert_eq!(service.life.restarts, 1);
        assert_eq!(service.life.window_restarts, 1);
        assert_eq!(service.retired_exit_code, None);
        assert_eq!(SPAWN_COUNT.load(Ordering::SeqCst), 1);
        assert_eq!(service.task.raw(), 103);
        assert_ne!(service.client_ep.raw(), HANDLE_NULL);
        assert_ne!(service.ping_ep.raw(), HANDLE_NULL);
    }

    #[test]
    fn shutdown_exit_completion_never_requests_restart() {
        let _guard = TEST_LOCK.lock().unwrap();
        reset_stubs();
        let mut service = service();
        assert!(service.life.spawned(1, 10));
        service.task = OwnedHandle::new(19);
        service.life.retirement_started();
        service.restart_after_retire = false;
        assert!(observe_exit_event(&mut service, 1, 9));
        assert!(!service.restart_after_retire);
        service.task = OwnedHandle::none();
        let code = take_closed_retirement(&mut service).unwrap();
        assert_eq!(service.life.complete_retirement(false, code, 11), None);
        assert_eq!(service.life.state, lifecycle::State::Failed);
        assert_eq!(service.life.window_restarts, 0);
    }

    #[test]
    fn actual_exit_event_and_later_poll_cannot_restart_twice() {
        let _guard = TEST_LOCK.lock().unwrap();
        reset_stubs();
        let mut service = service();
        assert!(service.life.spawned(1, 10));
        service.task = OwnedHandle::new(20);
        service.client_ep = OwnedHandle::new(21);
        service.ping_ep = OwnedHandle::new(22);
        fail_close_once(21);

        process_exit_event(1, &mut service, 1, 42, 2, 3, 1);
        assert_eq!(service.retired_exit_code, Some(42));
        assert_eq!(SPAWN_COUNT.load(Ordering::SeqCst), 0);
        assert_eq!(service.client_ep.raw(), 21);

        // The old event is stale once completion eventually installs gen 2;
        // a poll retry closes the failed endpoint and performs one restart.
        poll_retiring(1, &mut service, 2, 3, 1);
        assert_eq!(service.life.generation, 2);
        assert_eq!(service.life.restarts, 1);
        assert_eq!(SPAWN_COUNT.load(Ordering::SeqCst), 1);
        process_exit_event(1, &mut service, 1, 99, 2, 3, 1);
        assert_eq!(service.life.generation, 2);
        assert_eq!(service.life.restarts, 1);
        assert_eq!(SPAWN_COUNT.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn shutdown_keeps_live_task_owned_until_wait_confirms_exit() {
        let _guard = TEST_LOCK.lock().unwrap();
        reset_stubs();
        WAIT_STATUS.store(0, Ordering::SeqCst);
        EXIT_AFTER_SLEEP.store(1, Ordering::SeqCst);
        let mut service = service();
        assert!(service.life.spawned(1, 10));
        service.task = OwnedHandle::new(31);
        service.client_ep = OwnedHandle::new(32);
        service.ping_ep = OwnedHandle::new(33);

        shutdown(core::slice::from_mut(&mut service), 4, 5, 1, 2);

        assert_eq!(service.task.raw(), HANDLE_NULL);
        assert_eq!(service.client_ep.raw(), HANDLE_NULL);
        assert_eq!(service.ping_ep.raw(), HANDLE_NULL);
        assert_eq!(service.retired_exit_code, None);
        assert_eq!(service.life.state, lifecycle::State::Failed);
        assert_eq!(service.life.restarts, 0);
        assert_eq!(SPAWN_COUNT.load(Ordering::SeqCst), 0);
        // Initial shutdown kill plus one nonblocking poll retry before the
        // mock sleep reports the confirmed exit.
        assert_eq!(KILL_COUNT.load(Ordering::SeqCst), 2);
    }

    #[test]
    fn failed_generation_watch_rolls_back_spawn_and_closes_owned_resources() {
        let _guard = TEST_LOCK.lock().unwrap();
        for failed_watch in [1, 2] {
            reset_stubs();
            WATCH_FAIL_CALL.store(failed_watch, Ordering::SeqCst);
            let mut service = service();

            assert_eq!(spawn_one(&mut service, 2, 3, 4), -5);

            assert_eq!(service.life.state, lifecycle::State::Boot);
            assert_eq!(service.life.generation, 0);
            assert_eq!(service.task.raw(), HANDLE_NULL);
            assert_eq!(service.client_ep.raw(), HANDLE_NULL);
            assert_eq!(service.ping_ep.raw(), HANDLE_NULL);
            assert_eq!(SPAWN_COUNT.load(Ordering::SeqCst), 1);
            assert_eq!(KILL_COUNT.load(Ordering::SeqCst), 1);
            // Both channel pairs, image, and task remain owned by SpawnAttempt
            // and are closed as its scope exits after confirmed rollback.
            assert_eq!(CLOSE_COUNT.load(Ordering::SeqCst), 6);
        }
    }

    #[test]
    fn full_registry_reply_queue_stops_receiving_and_flush_preserves_fifo() {
        let _guard = TEST_LOCK.lock().unwrap();
        reset_stubs();
        let mut services = [service()];
        assert!(services[0].life.spawned(1, 10));
        services[0].client_ep = OwnedHandle::new(41);

        let mut replies = ReplyQueue::new();
        for status in 0..16 {
            assert!(replies.push(PendingReply {
                status,
                service_index: 0,
                generation: 1,
            }));
        }
        registry_drain(50, &services, 1, &mut replies);
        // Direct replies use their own endpoint, so a full legacy reply queue
        // no longer stops the manager from consuming requests.  The mock
        // reports WOULD_BLOCK, which ends the drain after one probe.
        assert_eq!(REGISTRY_RECV_COUNT.load(Ordering::SeqCst), 1);

        // A blocked channel leaves the head queued. Once writable, each
        // response is removed in its original order.
        REGISTRY_REPLY_STATUS.store(WOULD_BLOCK as i32, Ordering::SeqCst);
        flush_registry_replies(50, &services, 1, &mut replies);
        assert_eq!(replies.len, 16);
        assert_eq!(*REGISTRY_REPLY_LOG.lock().unwrap(), vec![0]);

        REGISTRY_REPLY_STATUS.store(0, Ordering::SeqCst);
        flush_registry_replies(50, &services, 1, &mut replies);
        assert_eq!(replies.len, 0);
        let sent = REGISTRY_REPLY_LOG.lock().unwrap();
        assert_eq!(sent.len(), 17);
        assert_eq!(sent[0], 0);
        assert_eq!(&sent[1..], &(0..16).collect::<std::vec::Vec<_>>());
    }

    #[test]
    fn peer_acl_accepts_uid_primary_group_supplementary_group_and_caps() {
        let root = PeerCreds { valid: 1, euid: 0, egid: 0, ..Default::default() };
        assert!(peer_allowed(&root, 0, ANY_GID, 0));
        assert!(!peer_allowed(&root, 1000, ANY_GID, 0));

        let mut member = PeerCreds { valid: 1, euid: 1000, egid: 1000,
                                     ..Default::default() };
        assert!(!peer_allowed(&member, 0, ANY_GID, 0));
        member.egid = 2;
        assert!(peer_allowed(&member, 0, 2, 0));
        member.egid = 1000;
        member.ngroups = 2;
        member.groups[0] = 7;
        member.groups[1] = 2;
        assert!(peer_allowed(&member, 0, 2, 0));
        assert!(!peer_allowed(&member, 0, 3, 0));
        member.cap_effective = (1u64 << 17) | (1u64 << 21);
        assert!(peer_allowed(&member, 0, 3, (1u64 << 21)));
        assert!(!peer_allowed(&member, 0, 3, 1 << 10));
        assert!(peer_allowed(&member, ANY_UID, ANY_GID, 0));
        let invalid = PeerCreds { valid: 0, ..Default::default() };
        assert!(!peer_allowed(&invalid, ANY_UID, ANY_GID, 0));
    }
}
