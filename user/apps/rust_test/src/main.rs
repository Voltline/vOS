// FILE: user/apps/rust_test/src/main.rs
// Checks the parts of Rust's std that rest on vOS: files, threads and their synchronization,
// thread-local storage, time, processes and pipes, TCP, UDP, and Unix sockets, randomness,
// unwinding, and 128-bit arithmetic. Prints one line per check and "[TEST] rust_test: PASS"
// when all pass.

use std::collections::HashMap;
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{Ipv4Addr, TcpListener, TcpStream, UdpSocket};
use std::os::unix::fs::PermissionsExt;
use std::os::unix::net::UnixStream;
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Barrier, Condvar, Mutex, RwLock};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};
use std::{env, fs, panic, thread};

type Check = fn() -> Result<String, String>;

fn ensure(ok: bool, what: &str) -> Result<(), String> {
    if ok { Ok(()) } else { Err(what.to_string()) }
}

fn files() -> Result<String, String> {
    let dir = env::temp_dir().join(format!("rust_test.{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(dir.join("a/b")).map_err(|e| e.to_string())?;
    let p = dir.join("a/b/f.txt");
    fs::write(&p, b"line one\nline two\n").map_err(|e| e.to_string())?;
    let mut f = fs::OpenOptions::new().append(true).open(&p).map_err(|e| e.to_string())?;
    f.write_all(b"line three\n").map_err(|e| e.to_string())?;
    drop(f);
    let text = fs::read_to_string(&p).map_err(|e| e.to_string())?;
    ensure(text.lines().count() == 3, "three lines back")?;
    let meta = fs::metadata(&p).map_err(|e| e.to_string())?;
    ensure(meta.len() == 29 && meta.is_file(), "size and kind")?;
    fs::set_permissions(&p, fs::Permissions::from_mode(0o600)).map_err(|e| e.to_string())?;
    let mode = fs::metadata(&p).map_err(|e| e.to_string())?.permissions().mode() & 0o777;
    ensure(mode == 0o600, "chmod")?;
    fs::rename(&p, dir.join("a/g.txt")).map_err(|e| e.to_string())?;
    std::os::unix::fs::symlink("g.txt", dir.join("a/link")).map_err(|e| e.to_string())?;
    ensure(fs::read_link(dir.join("a/link")).map_err(|e| e.to_string())? == std::path::Path::new("g.txt"), "symlink")?;
    let mut names: Vec<String> = fs::read_dir(dir.join("a")).map_err(|e| e.to_string())?
        .map(|e| e.unwrap().file_name().into_string().unwrap()).collect();
    names.sort();
    ensure(names == ["b", "g.txt", "link"], "read_dir")?;
    let modified = fs::metadata(dir.join("a/g.txt")).and_then(|m| m.modified()).map_err(|e| e.to_string())?;
    ensure(modified.elapsed().map(|d| d < Duration::from_secs(60)).unwrap_or(true), "mtime")?;
    fs::remove_dir_all(&dir).map_err(|e| e.to_string())?;
    ensure(!dir.exists(), "remove_dir_all")?;
    Ok(format!("{} entries", names.len()))
}

fn threads() -> Result<String, String> {
    let counter = Arc::new(Mutex::new(0u64));
    let handles: Vec<_> = (0..8).map(|i| {
        let c = Arc::clone(&counter);
        thread::Builder::new().name(format!("worker{i}")).spawn(move || {
            for _ in 0..1000 { *c.lock().unwrap() += 1; }
            thread::current().name().unwrap().to_string()
        }).unwrap()
    }).collect();
    let names: Vec<String> = handles.into_iter().map(|h| h.join().unwrap()).collect();
    ensure(*counter.lock().unwrap() == 8000, "mutex count")?;
    ensure(names[3] == "worker3", "thread names")?;

    let (tx, rx) = mpsc::channel();
    for i in 0..4u32 { let tx = tx.clone(); thread::spawn(move || tx.send(i * i).unwrap()); }
    drop(tx);
    let sum: u32 = rx.iter().sum();
    ensure(sum == 14, "channel")?;

    let barrier = Barrier::new(4);
    let hits = AtomicUsize::new(0);
    let shared = RwLock::new(vec![1, 2, 3]);
    thread::scope(|s| {
        for _ in 0..4 {
            s.spawn(|| {
                barrier.wait();
                hits.fetch_add(shared.read().unwrap().len(), Ordering::SeqCst);
            });
        }
    });
    ensure(hits.load(Ordering::SeqCst) == 12, "barrier and rwlock")?;

    let pair = Arc::new((Mutex::new(false), Condvar::new()));
    let p2 = Arc::clone(&pair);
    let t = thread::spawn(move || {
        thread::sleep(Duration::from_millis(20));
        *p2.0.lock().unwrap() = true;
        p2.1.notify_one();
    });
    let (lock, cv) = &*pair;
    let guard = cv.wait_timeout_while(lock.lock().unwrap(), Duration::from_secs(10), |ready| !*ready).unwrap();
    ensure(*guard.0 && !guard.1.timed_out(), "condvar")?;
    drop(guard);
    t.join().unwrap();

    let parked = thread::current();
    let t = thread::spawn(move || parked.unpark());
    thread::park_timeout(Duration::from_secs(10));
    t.join().unwrap();
    Ok(format!("{} threads", names.len()))
}

thread_local! { static TLS: std::cell::Cell<u32> = const { std::cell::Cell::new(7) }; }

fn tls() -> Result<String, String> {
    TLS.with(|v| v.set(100));
    let other = thread::spawn(|| { TLS.with(|v| { let was = v.get(); v.set(5); was }) }).join().unwrap();
    ensure(other == 7 && TLS.with(|v| v.get()) == 100, "thread_local")?;
    Ok("separate per thread".into())
}

fn time() -> Result<String, String> {
    let now = SystemTime::now().duration_since(UNIX_EPOCH).map_err(|e| e.to_string())?;
    ensure(now.as_secs() > 1_700_000_000, "wall clock after 2023")?;
    let t = Instant::now();
    thread::sleep(Duration::from_millis(50));
    let e = t.elapsed();
    ensure(e >= Duration::from_millis(50) && e < Duration::from_secs(5), "sleep")?;
    Ok(format!("slept {} ms", e.as_millis()))
}

fn process() -> Result<String, String> {
    let out = Command::new("/bin/sh").args(["-c", "echo out-$0; echo err >&2; exit 3", "x"])
        .output().map_err(|e| e.to_string())?;
    ensure(out.stdout == b"out-x\n" && out.stderr == b"err\n" && out.status.code() == Some(3), "output and status")?;
    let mut child = Command::new("/bin/cat").stdin(Stdio::piped()).stdout(Stdio::piped())
        .spawn().map_err(|e| e.to_string())?;
    child.stdin.take().unwrap().write_all(b"through a pipe").map_err(|e| e.to_string())?;
    let out = child.wait_with_output().map_err(|e| e.to_string())?;
    ensure(out.stdout == b"through a pipe", "pipes")?;
    let out = Command::new("/bin/sh").args(["-c", "echo $RT_VAR"]).env("RT_VAR", "set-by-rust")
        .output().map_err(|e| e.to_string())?;
    ensure(out.stdout == b"set-by-rust\n", "env")?;
    let missing = Command::new("/no/such/program").status();
    ensure(missing.map_err(|e| e.kind()) == Err(std::io::ErrorKind::NotFound), "spawn error")?;
    Ok("sh and cat".into())
}

fn network() -> Result<String, String> {
    let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).map_err(|e| e.to_string())?;
    let addr = listener.local_addr().map_err(|e| e.to_string())?;
    let server = thread::spawn(move || {
        let (mut s, _) = listener.accept().unwrap();
        let mut line = String::new();
        BufReader::new(s.try_clone().unwrap()).read_line(&mut line).unwrap();
        s.write_all(line.to_uppercase().as_bytes()).unwrap();
    });
    let mut c = TcpStream::connect(addr).map_err(|e| e.to_string())?;
    c.set_read_timeout(Some(Duration::from_secs(10))).map_err(|e| e.to_string())?;
    c.write_all(b"hello tcp\n").map_err(|e| e.to_string())?;
    let mut back = String::new();
    c.read_to_string(&mut back).map_err(|e| e.to_string())?;
    server.join().unwrap();
    ensure(back == "HELLO TCP\n", "tcp echo")?;

    let a = UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).map_err(|e| e.to_string())?;
    let b = UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).map_err(|e| e.to_string())?;
    a.send_to(b"datagram", b.local_addr().unwrap()).map_err(|e| e.to_string())?;
    let mut buf = [0u8; 32];
    b.set_read_timeout(Some(Duration::from_secs(10))).map_err(|e| e.to_string())?;
    let (n, from) = b.recv_from(&mut buf).map_err(|e| e.to_string())?;
    ensure(&buf[..n] == b"datagram" && from == a.local_addr().unwrap(), "udp")?;

    let (mut x, mut y) = UnixStream::pair().map_err(|e| e.to_string())?;
    x.write_all(b"unix").map_err(|e| e.to_string())?;
    let mut ub = [0u8; 4];
    y.read_exact(&mut ub).map_err(|e| e.to_string())?;
    ensure(&ub == b"unix", "unix socket pair")?;
    Ok(format!("tcp port {}", addr.port()))
}

fn random_and_maps() -> Result<String, String> {
    let mut m = HashMap::new();
    for i in 0..10_000u32 { m.insert(i.to_string(), i); }
    ensure(m["4242"] == 4242 && m.len() == 10_000, "hashmap")?;
    let s1 = std::hash::BuildHasher::hash_one(&std::collections::hash_map::RandomState::new(), 1);
    let s2 = std::hash::BuildHasher::hash_one(&std::collections::hash_map::RandomState::new(), 1);
    let v: Vec<u8> = vec![0xa5; 64 << 20];
    ensure(v.iter().rev().step_by(4096).all(|&b| b == 0xa5), "64 MiB allocation")?;
    Ok(format!("seeds differ: {}", s1 != s2))
}

fn unwinding() -> Result<String, String> {
    panic::set_hook(Box::new(|_| {}));
    let r = panic::catch_unwind(|| {
        let v: Vec<i32> = Vec::new();
        #[allow(unconditional_panic)]
        v[std::hint::black_box(3)]
    });
    let joined = thread::spawn(|| -> i32 { panic!("in a thread") }).join();
    let _ = panic::take_hook();
    ensure(r.is_err(), "catch_unwind")?;
    ensure(joined.is_err(), "panic in a thread")?;
    Ok("caught".into())
}

fn arithmetic() -> Result<String, String> {
    let a: u128 = std::hint::black_box(0xffff_ffff_ffff_ffff_ffff_ffff_ffff_fffe);
    let d = std::hint::black_box(0x1_0000_0001u128);
    let (q, r) = (a / d, a % d);
    let f = std::hint::black_box(2.0f64).sqrt() * std::hint::black_box(3.0f64).powf(0.5);
    ensure(q == 0xffff_ffff_0000_0000_ffff_fffe && r == 0x1_0000_0000 && q * d + r == a, "u128 division")?;
    ensure(format!("{f:.6}") == "2.449490", "float formatting")?;
    ensure(format!("{}", i128::MIN) == "-170141183460469231731687303715884105728", "i128")?;
    Ok(format!("{q:x}"))
}

fn main() {
    let checks: [(&str, Check); 9] = [
        ("files", files), ("threads", threads), ("tls", tls), ("time", time), ("process", process),
        ("network", network), ("random", random_and_maps), ("unwind", unwinding), ("arith", arithmetic),
    ];
    let args: Vec<String> = env::args().collect();
    println!("rust_test: {} on {}, {} CPUs", args[0], env::consts::ARCH,
             thread::available_parallelism().map(|n| n.get()).unwrap_or(0));
    let mut failed = 0;
    for (name, check) in checks {
        match check() {
            Ok(detail) => println!("  ok   {name}: {detail}"),
            Err(what) => { failed += 1; println!("  FAIL {name}: {what}"); }
        }
    }
    if failed == 0 {
        println!("[TEST] rust_test: PASS ({} checks)", checks.len());
    } else {
        println!("[TEST] rust_test: FAIL ({failed} of {})", checks.len());
        std::process::exit(1);
    }
}
