// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

use bytes::Bytes;
use http_body_util::{BodyExt, Full};
use hyper::service::service_fn;
use hyper::{Request, Response};
use hyper_util::rt::TokioIo;
use rayon::prelude::*;
use std::convert::Infallible;
use std::io;
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream, UnixStream};

fn wake() -> io::Result<()> {
    let mut poll = mio::Poll::new()?;
    let mut events = mio::Events::with_capacity(8);
    let token = mio::Token(72);
    let sender = Arc::new(mio::Waker::new(poll.registry(), token)?);
    // Verify successive edges too. An unread eventfd must be rearmed correctly.
    for _ in 0..4 {
        let waker = sender.clone();
        thread::spawn(move || waker.wake()).join().unwrap()?;
        poll.poll(&mut events, Some(Duration::from_secs(1)))?;
        assert!(events.iter().any(|event| event.token() == token));
    }
    Ok(())
}

async fn work() -> Result<(), Box<dyn std::error::Error>> {
    tokio::time::sleep(Duration::from_millis(2)).await;
    let (mut tx, mut rx) = UnixStream::pair()?;
    let peer = rx.peer_cred()?;
    assert_eq!((peer.uid(), peer.gid()), (1000, 1000));
    assert_eq!(peer.pid(), Some(std::process::id() as i32));
    let writer = tokio::spawn(async move {
        for _ in 0..64 {
            tx.write_all(&[0xa5; 16384]).await.unwrap();
        }
    });
    let mut msg = Vec::new();
    rx.read_to_end(&mut msg).await?;
    writer.await?;
    assert_eq!(msg.len(), 1 << 20);
    assert!(msg.iter().all(|&b| b == 0xa5));
    tokio::fs::write("async-data", &msg).await?;
    assert_eq!(tokio::fs::read("async-data").await?, msg);
    tokio::fs::remove_file("async-data").await?;
    let child = tokio::process::Command::new("/bin/sh")
        .args(["-c", "echo child"])
        .output()
        .await?;
    assert_eq!(child.stdout, b"child\n");
    println!("Tokio timers, Unix stream, file and process passed");

    for addr in ["127.0.0.1:0", "[::1]:0"] {
        let listener = TcpListener::bind(addr).await?;
        let addr = listener.local_addr()?;
        let serving = tokio::spawn(async move {
            let (stream, _) = listener.accept().await.unwrap();
            let handler = service_fn(|req: Request<hyper::body::Incoming>| async {
                assert_eq!(req.uri().path(), "/tunix");
                let body = req.collect().await.unwrap().to_bytes();
                Ok::<_, Infallible>(Response::new(Full::new(body)))
            });
            hyper::server::conn::http1::Builder::new()
                .serve_connection(TokioIo::new(stream), handler)
                .await
                .unwrap();
        });
        let (mut client, conn) =
            hyper::client::conn::http1::handshake(TokioIo::new(TcpStream::connect(addr).await?))
                .await?;
        let driving = tokio::spawn(conn);
        let data = Bytes::from(vec![42; 64 * 1024]);
        let timer = Instant::now();
        for _ in 0..8 {
            let request = Request::post("/tunix")
                .header("Host", "localhost")
                .body(Full::new(data.clone()))?;
            let result = client.send_request(request).await?;
            assert_eq!(result.status(), 200);
            assert_eq!(result.collect().await?.to_bytes(), data);
        }
        println!(
            "Hyper {addr} 8x64KiB echo {} us",
            timer.elapsed().as_micros()
        );
        drop(client);
        driving.await??;
        serving.await?;
    }
    Ok(())
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let n = thread::available_parallelism()?.get();
    assert_ne!(getrandom::u64().unwrap(), 0);
    let sum = (0..1_000_000u64)
        .into_par_iter()
        .map(|i| i * i)
        .sum::<u64>();
    assert_eq!(sum, 333332833333500000);
    assert_eq!(rayon::current_num_threads(), n);
    println!("Rayon ({n} workers) and getrandom passed");
    wake()?;
    println!("Mio repeated eventfd edges passed");
    let rt = tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()?;
    rt.block_on(async { tokio::time::timeout(Duration::from_secs(30), work()).await })??;
    Ok(())
}
