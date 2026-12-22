use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::Arc;

pub struct Response {
    pub status: &'static str,
    pub headers: String,
    pub body: Vec<u8>,
}

/// Serves `respond(method, path)` on a loopback port until the process ends.
pub fn serve(respond: impl Fn(&str, &str) -> Response + Send + Sync + 'static) -> u16 {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let respond = Arc::new(respond);
    std::thread::spawn(move || {
        for stream in listener.incoming().flatten() {
            let respond = respond.clone();
            std::thread::spawn(move || answer(stream, respond.as_ref()));
        }
    });
    port
}

fn answer(stream: TcpStream, respond: &(dyn Fn(&str, &str) -> Response + Send + Sync)) {
    let mut reader = BufReader::new(stream.try_clone().unwrap());
    let mut request = String::new();
    if reader.read_line(&mut request).unwrap_or(0) == 0 {
        return;
    }
    let mut body_len = 0;
    let mut range = None;
    loop {
        let mut line = String::new();
        if reader.read_line(&mut line).unwrap_or(0) == 0 || line.trim().is_empty() {
            break;
        }
        let (name, value) = line.split_once(':').unwrap_or((&line, ""));
        match name.to_ascii_lowercase().as_str() {
            "content-length" => body_len = value.trim().parse().unwrap(),
            "range" => range = value.trim().strip_prefix("bytes=").map(str::to_string),
            _ => {}
        }
    }
    let _ = reader.read_exact(&mut vec![0; body_len]);

    let mut parts = request.split_whitespace();
    let (method, path) = (parts.next().unwrap(), parts.next().unwrap());
    let mut response = respond(method, path);
    let range = range.filter(|_| !response.body.is_empty());
    if let Some((first, last)) = range.as_deref().and_then(|r| r.split_once('-')) {
        let first: usize = first.parse().unwrap();
        let total = response.body.len();
        let last = last.parse().unwrap_or(total - 1).min(total - 1);
        response.status = "206 Partial Content";
        response.headers += &format!("Content-Range: bytes {first}-{last}/{total}\r\n");
        response.body = response.body[first..=last].to_vec();
    }
    let mut stream = stream;
    let _ = write!(
        stream,
        "HTTP/1.1 {}\r\n{}Content-Length: {}\r\nConnection: close\r\n\r\n",
        response.status,
        response.headers,
        response.body.len()
    );
    if method != "HEAD" {
        let _ = stream.write_all(&response.body);
    }
}

pub fn ok(body: &str) -> Response {
    Response {
        status: "200 OK",
        headers: String::new(),
        body: body.as_bytes().to_vec(),
    }
}

pub fn not_found() -> Response {
    Response {
        status: "404 Not Found",
        headers: String::new(),
        body: Vec::new(),
    }
}
