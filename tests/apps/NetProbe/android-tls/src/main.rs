use rustls::pki_types::{pem::PemObject, CertificateDer, PrivateKeyDer};
use rustls::server::{AcceptedAlert, Acceptor};
use rustls::{ServerConfig, ServerConnection, Stream};
use std::error::Error;
use std::io::{self, BufRead, BufReader, Read, Write};
use std::net::{Ipv4Addr, TcpListener, TcpStream};
use std::path::Path;
use std::sync::Arc;
use std::time::Duration;

const BODY: &[u8] = b"{\"fixture\":\"ioswine-loopback-v1\"}\n";

fn send_alert((error, mut alert): (rustls::Error, AcceptedAlert), tcp: &mut TcpStream) -> io::Error {
    let _ = alert.write_all(tcp);
    io::Error::new(io::ErrorKind::InvalidData, error)
}

fn handshake(
    tcp: &mut TcpStream,
    config: Arc<ServerConfig>,
    id: u8,
) -> io::Result<Option<ServerConnection>> {
    let mut acceptor = Acceptor::default();
    let mut received = false;
    let accepted = loop {
        let n = acceptor.read_tls(tcp)?;
        if n == 0 {
            if received {
                return Err(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    "incomplete ClientHello",
                ));
            }
            println!("conn={id} tcp closed without data");
            return Ok(None);
        }
        if !received {
            println!("conn={id} tcp client bytes first_read={n}");
            received = true;
        }
        if let Some(hello) = acceptor.accept().map_err(|e| send_alert(e, tcp))? {
            break hello;
        }
    };
    println!("conn={id} tls ClientHello");
    let mut tls = accepted
        .into_connection(config)
        .map_err(|e| send_alert(e, tcp))?;
    while tls.is_handshaking() {
        tls.complete_io(tcp)?;
    }
    println!("conn={id} tls negotiated {:?}", tls.protocol_version().unwrap());
    Ok(Some(tls))
}

fn respond(tls: &mut ServerConnection, tcp: &mut TcpStream, id: u8) -> io::Result<()> {
    let mut stream = Stream::new(tls, tcp);
    let mut headers = BufReader::new((&mut stream).take(8192));
    let mut line = Vec::new();
    headers.read_until(b'\n', &mut line)?;
    let fixture = line == b"GET /fixture.json HTTP/1.1\r\n"
        || line == b"GET /fixture.json HTTP/1.0\r\n";
    loop {
        line.clear();
        if headers.read_until(b'\n', &mut line)? == 0 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "missing header terminator within 8 KiB",
            ));
        }
        if line == b"\r\n" {
            break;
        }
    }
    if fixture {
        println!("conn={id} https GET received /fixture.json");
        write!(
            stream,
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\
             Cache-Control: no-store\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
            BODY.len()
        )?;
        stream.write_all(BODY)?;
        stream.flush()?;
        println!("conn={id} GET /fixture.json status=200 bytes={}", BODY.len());
    } else {
        stream.write_all(
            b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        )?;
        stream.flush()?;
        println!("conn={id} https other status=404");
    }
    stream.conn.send_close_notify();
    stream.flush()
}

fn main() -> Result<(), Box<dyn Error>> {
    let args: Vec<_> = std::env::args().collect();
    if !(2..=5).contains(&args.len()) {
        return Err("usage: netprobe-tls IDENTITY_DIR [PORT [CONNECTIONS [SECONDS]]]".into());
    }
    let dir = Path::new(&args[1]);
    let port = args.get(2).map_or("0", String::as_str).parse::<u16>()?;
    let limit = args.get(3).map_or("8", String::as_str).parse::<u8>()?;
    let seconds = args.get(4).map_or("120", String::as_str).parse::<u64>()?;
    if !(1..=32).contains(&limit) || !(1..=300).contains(&seconds) {
        return Err("CONNECTIONS must be 1..32; SECONDS must be 1..300".into());
    }
    let leaf = CertificateDer::from_pem_file(dir.join("server.pem"))?;
    let key = PrivateKeyDer::from_pem_file(dir.join("server.key"))?;
    let config = Arc::new(
        ServerConfig::builder()
            .with_no_client_auth()
            .with_single_cert(vec![leaf], key)?,
    );
    let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, port))?;

    // Bound the whole process even if a connected peer slowly trickles data.
    std::thread::spawn(move || {
        std::thread::sleep(Duration::from_secs(seconds));
        println!("shutdown deadline");
        std::process::exit(124);
    });
    println!("PORT={}", listener.local_addr()?.port());
    for id in 1..=limit {
        let (mut tcp, _) = listener.accept()?;
        println!("conn={id} tcp accepted");
        let timeout = Some(Duration::from_secs(25));
        tcp.set_read_timeout(timeout)?;
        tcp.set_write_timeout(timeout)?;
        match handshake(&mut tcp, Arc::clone(&config), id) {
            Ok(Some(mut tls)) => {
                if let Err(e) = respond(&mut tls, &mut tcp, id) {
                    println!("conn={id} https error={e}");
                }
            }
            Ok(None) => (),
            Err(e) => println!("conn={id} handshake error={e}"),
        }
    }
    println!("shutdown connection limit={limit}");
    Ok(())
}
