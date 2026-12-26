// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

use std::fs;
use std::io::{self, Read, Write};
use std::mem::{align_of, offset_of, size_of, size_of_val};
use std::net::{TcpListener, TcpStream, UdpSocket};
use std::os::fd::AsRawFd;
use std::os::unix::fs::{FileExt, MetadataExt, symlink};
use std::os::unix::net::{UnixListener, UnixStream};
use std::os::unix::process::ExitStatusExt;
use std::panic::{self, catch_unwind};
use std::process::Command;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Barrier, Condvar, Mutex, OnceLock, RwLock};
use std::time::{Duration, Instant, SystemTime};
use std::{env, thread};
use tunix::{Channel, Scope, SharedMemory, sys};

unsafe extern "C" {
    fn tunix_c_layout(n: *mut usize) -> *const usize;
    fn tunix_c_device(maj: u32, min: u32) -> u64;
    fn tunix_cpp_callback(callback: extern "C" fn(i32) -> i32) -> i32;
}

#[inline(never)]
fn shadow_pointer() -> usize {
    let mut mask = 0;
    let mut ssp = 0usize;
    unsafe {
        assert_eq!(sys::shadow_stack_status(&mut mask), 0);
        core::arch::asm!("rdsspq {}", inout(reg) ssp, options(nostack, nomem));
    }
    assert_eq!(mask, 1);
    assert_ne!(ssp, 0);
    ssp
}

fn check_cet() {
    shadow_pointer();
}

fn abi() {
    use libc::*;
    let mut layout = Vec::new();
    macro_rules! layout {
        ($t:ty) => {
            layout.extend([size_of::<$t>(), align_of::<$t>()])
        };
        ($t:ty, $field:ident) => {{
            layout!($t);
            layout.push(offset_of!($t, $field));
        }};
    }
    layout!(stat, st_size);
    layout.push(offset_of!(stat, st_ctim));
    layout!(dirent, d_name);
    layout!(sockaddr_in6, sin6_addr);
    layout!(in6_addr, s6_addr);
    layout!(sockaddr_un, sun_path);
    layout!(msghdr, msg_iovlen);
    layout!(epoll_event, u64);
    layout!(sigaction, sa_sigaction);
    layout.push(offset_of!(sigaction, sa_mask));
    layout.push(offset_of!(sigaction, sa_flags));
    layout!(siginfo_t);
    layout!(sigset_t);
    layout!(pthread_attr_t);
    layout!(pthread_t);
    layout!(pthread_mutex_t);
    layout!(pthread_cond_t);
    layout!(pthread_rwlock_t);
    layout!(sem_t);
    layout!(posix_spawnattr_t);
    layout!(posix_spawn_file_actions_t);
    layout!(timespec, tv_nsec);
    layout!(termios, c_cc);
    layout!(winsize, ws_xpixel);
    layout!(ucred, uid);
    layout!(linger, l_linger);
    layout!(ip_mreqn, imr_ifindex);
    layout!(ip_mreq_source, imr_sourceaddr);
    layout.extend([
        PTHREAD_STACK_MIN,
        POLLRDHUP as usize,
        EPOLLRDHUP as usize,
        O_CLOEXEC as usize,
        SOCK_NONBLOCK as usize,
        TU_RIGHT_TRANSFER as usize,
        EPOLLET as u32 as usize,
        TIOCGWINSZ as usize,
    ]);
    let mut count = 0;
    unsafe {
        let data = tunix_c_layout(&mut count);
        assert_eq!(std::slice::from_raw_parts(data, count), layout);
        assert_eq!(tunix_c_device(0x12345, 0x87654), makedev(0x12345, 0x87654));
    }
    println!("ABI: {} native layout and constant checks", count);
}

static DROPPED: AtomicUsize = AtomicUsize::new(0);
struct Guard;
impl Drop for Guard {
    fn drop(&mut self) {
        DROPPED.fetch_add(1, Ordering::Release);
    }
}

thread_local! { static KEY: Guard = const { Guard }; }

#[inline(never)]
fn descend_to(n: usize, leaf: fn()) {
    let array = [n as u8; 256];
    std::hint::black_box(&array);
    if n > 0 {
        descend_to(n - 1, leaf);
    } else {
        leaf();
    }
    std::hint::black_box(&array);
}

fn descend(n: usize) {
    descend_to(n, check_cet);
}

// Run before creating workers. The forked child must return through the
// copied chain. A separate panic must unwind across more than one sealed
// page and leave the original SSP intact at the catch site.
fn shadow_growth() {
    static CHILD: AtomicUsize = AtomicUsize::new(0);
    let start = shadow_pointer();
    descend_to(1500, || {
        let pid = unsafe { libc::fork() };
        assert!(pid >= 0);
        CHILD.store(pid as usize, Ordering::Relaxed);
    });
    let pid = CHILD.load(Ordering::Relaxed) as libc::pid_t;
    if pid == 0 {
        unsafe { libc::_exit((shadow_pointer() != start) as i32) }
    }
    let mut result = 0;
    assert_eq!(unsafe { libc::waitpid(pid, &mut result, 0) }, pid);
    assert!(libc::WIFEXITED(result) && libc::WEXITSTATUS(result) == 0);
    let old = panic::take_hook();
    panic::set_hook(Box::new(|_| {}));
    let error = catch_unwind(|| descend_to(1500, || panic!("deep unwind")));
    panic::set_hook(old);
    assert!(error.is_err());
    assert_eq!(shadow_pointer(), start);
    println!("deep shadow-stack growth, fork and panic recovery passed");
}

extern "C" fn callback(value: i32) -> i32 {
    let result = catch_unwind(|| {
        let _guard = Guard;
        panic!("intentional mixed-frame unwind");
    });
    value + result.is_err() as i32
}

fn threads() {
    let n = thread::available_parallelism().unwrap().get();
    assert_eq!(
        n,
        env::var("TUNIX_BUILD_JOBS")
            .unwrap()
            .parse::<usize>()
            .unwrap()
    );
    // A worker that narrows its own mask must not change the process default
    // or size a new pool from the machine-wide online count.
    thread::spawn(|| {
        let configured = unsafe { libc::sysconf(libc::_SC_NPROCESSORS_CONF) };
        assert!(configured > 0);
        let words = (configured as usize).div_ceil(libc::CPU_SETSIZE as usize);
        let mut mask = vec![libc::cpu_set_t { __bits: 0 }; words];
        let bytes = size_of_val(&mask[..]);
        let id = unsafe { libc::pthread_self() };
        // SAFETY: the slice holds one native word for each group of CPUs.
        unsafe {
            assert_eq!(
                libc::pthread_getaffinity_np(id, bytes, mask.as_mut_ptr()),
                0
            );
        }
        let last = mask.iter().rposition(|word| word.__bits != 0).unwrap();
        let bit = 1u64 << mask[last].__bits.ilog2();
        mask.fill(libc::cpu_set_t { __bits: 0 });
        mask[last].__bits = bit;
        unsafe {
            assert_eq!(libc::pthread_setaffinity_np(id, bytes, mask.as_ptr()), 0);
        }
        assert_eq!(thread::available_parallelism().unwrap().get(), 1);
    })
    .join()
    .unwrap();
    assert_eq!(thread::available_parallelism().unwrap().get(), n);
    let start = Barrier::new(n);
    let once = OnceLock::new();
    let count = Mutex::new(0);
    let total = RwLock::new(0);
    thread::scope(|scope| {
        for _ in 0..n {
            scope.spawn(|| {
                check_cet();
                KEY.with(|_| ());
                start.wait();
                descend(std::hint::black_box(1500));
                for _ in 0..2000 {
                    *count.lock().unwrap() += *once.get_or_init(|| 1);
                    *total.write().unwrap() += 1;
                    assert!(*total.read().unwrap() > 0);
                }
            });
        }
    });
    assert_eq!(*count.lock().unwrap(), n * 2000);
    assert_eq!(*total.read().unwrap(), n * 2000);
    assert_eq!(DROPPED.load(Ordering::Acquire), n);
    let state = Arc::new((Mutex::new(false), Condvar::new()));
    let other = Arc::clone(&state);
    let ready = state.0.lock().unwrap();
    let child = thread::spawn(move || {
        *other.0.lock().unwrap() = true;
        other.1.notify_one();
        thread::park();
        check_cet();
    });
    let ready = state.1.wait_while(ready, |v| !*v).unwrap();
    child.thread().unpark();
    child.join().unwrap();
    let begin = Instant::now();
    assert!(
        state
            .1
            .wait_timeout(ready, Duration::from_millis(5))
            .unwrap()
            .1
            .timed_out()
    );
    assert!(begin.elapsed() >= Duration::from_millis(5));
    let old = panic::take_hook();
    panic::set_hook(Box::new(|_| {}));
    let answer = unsafe { tunix_cpp_callback(callback) };
    let failure = thread::spawn(|| {
        let _guard = Guard;
        panic!("intentional thread unwind");
    })
    .join();
    panic::set_hook(old);
    assert_eq!(answer, 42);
    assert!(failure.is_err());
    assert_eq!(DROPPED.load(Ordering::Acquire), n + 2);
    check_cet();
    println!(
        "runtime: {n} workers, TLS destructors, stack growth, waits={:#x}, unwinding passed",
        unsafe { sys::tunix_sync_usable_waits() }
    );
}

fn files() -> io::Result<()> {
    assert_eq!(env::consts::OS, "tunix");
    assert_eq!(unsafe { libc::getuid() }, 1000);
    let cwd = env::current_dir()?;
    fs::create_dir("data")?;
    let file = fs::File::create_new("data/out")?;
    file.write_all_at(b"tunix", 8192)?;
    file.sync_all()?;
    let meta = file.metadata()?;
    assert_eq!(meta.len(), 8197);
    assert_eq!(meta.uid(), 1000);
    assert!(meta.modified()? <= SystemTime::now());
    drop(file);
    fs::rename("data/out", "data/native")?;
    symlink("native", "data/link")?;
    assert_eq!(fs::canonicalize("data/link")?, cwd.join("data/native"));
    assert_eq!(&fs::read("data/link")?[8192..], b"tunix");
    assert_eq!(
        fs::read_dir("data")?.collect::<io::Result<Vec<_>>>()?.len(),
        2
    );
    let result = Command::new("/bin/sh")
        .current_dir("data")
        .env("MESSAGE", "native")
        .args([
            "-c",
            "test -f link && echo $MESSAGE; echo stderr >&2; exit 42",
        ])
        .output()?;
    assert_eq!(result.status.code(), Some(42));
    assert_eq!(result.stdout, b"native\n");
    assert_eq!(result.stderr, b"stderr\n");
    assert_eq!(
        Command::new("/nonexistent").spawn().unwrap_err().kind(),
        io::ErrorKind::NotFound
    );
    fs::remove_dir_all("data")?;
    let mut entropy = [0; 64];
    assert_eq!(
        unsafe { libc::getentropy(entropy.as_mut_ptr().cast(), entropy.len()) },
        0
    );
    assert_ne!(entropy, [0; 64]);
    let large = Box::new(Aligned([0; 32]));
    assert_eq!(large.0.as_ptr() as usize % 16384, 0);
    println!("filesystem, process, aligned allocator and entropy passed");
    Ok(())
}

#[repr(align(16384))]
struct Aligned([u8; 32]);

fn ipc() -> io::Result<()> {
    let (tx, rx) = Channel::pair(true)?;
    let rights = tunix::rights(&tx)?;
    tunix::limit_rights(&tx, rights & !sys::TU_RIGHT_READ)?;
    assert!(tunix::limit_rights(&tx, rights).is_err());
    tx.send(b"test")?;
    assert_eq!(
        rx.receive(&mut [0; 2]).unwrap_err().raw_os_error(),
        Some(libc::EMSGSIZE)
    );
    let mut record = [0; 4];
    assert_eq!(rx.receive(&mut record)?, 4);
    assert_eq!(&record, b"test");
    let scope = Scope::new()?;
    let listener = scope.listen(c"test", 4)?;
    assert!(Scope::new()?.connect(c"test").is_err());
    let mut client = fs::File::from(scope.connect(c"test")?);
    let mut server = fs::File::from(listener.accept()?);
    client.write_all(b"call")?;
    server.read_exact(&mut record)?;
    assert_eq!(&record, b"call");
    let shm = SharedMemory::new(4096)?;
    shm.seal(sys::TU_SHM_SEAL_WRITE)?;
    assert_ne!(shm.seals()? & sys::TU_SHM_SEAL_WRITE, 0);
    let unix = UnixListener::bind("stream.sock")?;
    let mut tx = UnixStream::connect("stream.sock")?;
    let mut rx = unix.accept()?.0;
    let flags = unsafe { libc::fcntl(rx.as_raw_fd(), libc::F_GETFD) };
    assert_eq!(flags, libc::FD_CLOEXEC);
    tx.write_all(b"unix")?;
    rx.read_exact(&mut record)?;
    assert_eq!(&record, b"unix");
    fs::remove_file("stream.sock")?;
    println!(
        "channel short-read retry, capability narrowing, scoped listener and shared seals passed"
    );
    Ok(())
}

fn net() -> io::Result<()> {
    for address in ["127.0.0.1:0", "[::1]:0"] {
        let listener = TcpListener::bind(address)?;
        let mut tx = TcpStream::connect(listener.local_addr()?)?;
        let mut rx = listener.accept()?.0;
        tx.set_nodelay(true)?;
        tx.write_all(b"rust")?;
        let mut data = [0; 4];
        rx.read_exact(&mut data)?;
        assert_eq!(&data, b"rust");
        let sock = UdpSocket::bind(address)?;
        sock.set_read_timeout(Some(Duration::from_secs(1)))?;
        let peer = UdpSocket::bind(address)?;
        peer.send_to(b"test", sock.local_addr()?)?;
        assert_eq!(sock.recv_from(&mut data)?.0, 4);
        assert_eq!(&data, b"test");
    }
    println!("native IPv4/IPv6 TCP and UDP passed");
    Ok(())
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    check_cet();
    if env::args().nth(1).as_deref() == Some("--guard") {
        thread::Builder::new()
            .stack_size(65536)
            .spawn(|| descend(std::hint::black_box(1500)))?
            .join()
            .unwrap();
        panic!("stack guard was not enforced");
    }
    let status = Command::new(env::current_exe()?).arg("--guard").status()?;
    assert_eq!(status.signal(), Some(libc::SIGSEGV));
    abi();
    shadow_growth();
    files()?;
    threads();
    ipc()?;
    net()?;
    unsafe {
        let library = libloading::Library::new("libm.so.1")?;
        let sqrt = library.get::<unsafe extern "C" fn(f64) -> f64>(b"sqrt")?;
        assert_eq!(sqrt(49.0), 7.0);
    }
    let ready = Arc::new(Barrier::new(2));
    let go = ready.clone();
    let (tx, rx) = std::sync::mpsc::channel::<extern "C" fn() -> usize>();
    let other = thread::spawn(move || {
        ready.wait();
        let next = rx.recv().unwrap();
        assert_eq!(next(), 1);
        check_cet();
    });
    go.wait();
    // Keep the image live until its function pointers and all worker TLS
    // instances have retired. Never unwind an exception across this FFI.
    unsafe {
        let plugin = libloading::Library::new("librust_probe.so")?;
        let next = plugin.get::<extern "C" fn() -> usize>(b"next_call")?;
        assert_eq!(next(), 1);
        tx.send(*next)?;
        other.join().unwrap();
        assert_eq!(next(), 2);
        plugin.close()?;
    }
    assert!(!tunix::in_capability_mode()?);
    tunix::enter_capability_mode()?;
    assert!(tunix::in_capability_mode()?);
    assert!(fs::File::open("/bin/sh").is_err());
    println!("dynamic loading and capability confinement passed");
    Ok(())
}
