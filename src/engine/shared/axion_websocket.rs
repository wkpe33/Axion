use std::ffi::{c_char, CStr};
use std::fs::{self, OpenOptions};
use std::io::{ErrorKind, Read, Write};
use std::net::{IpAddr, SocketAddr, TcpStream};
use std::path::Path;
use std::time::Duration;

use tungstenite::client::IntoClientRequest;
use tungstenite::http::HeaderValue;
use tungstenite::protocol::WebSocketConfig;
use tungstenite::stream::MaybeTlsStream;
use tungstenite::{Error, Message, WebSocket};

type Socket = WebSocket<MaybeTlsStream<TcpStream>>;

fn credential(path: &Path, seed: &str) -> std::io::Result<String> {
    let read = || {
        let mut text = String::new();
        fs::File::open(path)?.take(65).read_to_string(&mut text)?;
        if text.len() != 64 || !text.bytes().all(|c| c.is_ascii_hexdigit()) {
            return Err(std::io::Error::new(
                ErrorKind::InvalidData,
                "Axion credential",
            ));
        }
        Ok(text)
    };
    match read() {
        Err(err) if err.kind() == ErrorKind::NotFound => {}
        result => return result,
    }
    // Publish only a complete credential, even if two clients start together.
    let temp = path.with_extension(format!("{}.tmp", &seed[..16]));
    let mut options = OpenOptions::new();
    options.write(true).create_new(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    let mut file = options.open(&temp)?;
    let saved = file
        .write_all(seed.as_bytes())
        .and_then(|()| file.sync_all());
    drop(file);
    let linked = saved.and_then(|()| fs::hard_link(&temp, path));
    let _ = fs::remove_file(&temp);
    match linked {
        Err(err) if err.kind() != ErrorKind::AlreadyExists => Err(err),
        _ => read(),
    }
}

fn connect(url: &str, path: &Path, seed: &str) -> Result<Socket, i32> {
    let mut request = url.into_client_request().map_err(|_| 1)?;
    if request.uri().scheme_str() != Some("wss")
        || request.uri().path_and_query().ok_or(1)?.as_str() != "/v1/ws"
    {
        return Err(1);
    }
    let ip: IpAddr = request
        .uri()
        .host()
        .ok_or(1)?
        .trim_matches(['[', ']'])
        .parse()
        .map_err(|_| 1)?;
    let addr = SocketAddr::new(ip, request.uri().port_u16().unwrap_or(443));
    let tcp = TcpStream::connect_timeout(&addr, Duration::from_secs(3)).map_err(|_| 2)?;
    tcp.set_nodelay(true).map_err(|_| 2)?;
    let stream = tcp.try_clone().map_err(|_| 2)?;
    tcp.set_read_timeout(Some(Duration::from_secs(3)))
        .map_err(|_| 2)?;
    tcp.set_write_timeout(Some(Duration::from_secs(2)))
        .map_err(|_| 2)?;
    let token = credential(path, seed).map_err(|_| 3)?;
    let mut authorization = HeaderValue::from_str(&format!("Bearer {token}")).map_err(|_| 3)?;
    authorization.set_sensitive(true);
    request.headers_mut().insert("Authorization", authorization);
    let config = WebSocketConfig::default()
        .max_message_size(Some(16 * 1024))
        .max_frame_size(Some(16 * 1024))
        .write_buffer_size(0)
        .max_write_buffer_size(32 * 1024);
    let (socket, _) = tungstenite::client_tls_with_config(request, tcp, Some(config), None)
        .map_err(|err| match err {
            tungstenite::HandshakeError::Failure(Error::Http(resp)) => {
                i32::from(resp.status().as_u16())
            }
            tungstenite::HandshakeError::Failure(Error::Io(_)) => 4,
            _ => 5,
        })?;
    stream
        .set_read_timeout(Some(Duration::from_millis(40)))
        .map_err(|_| 2)?;
    stream
        .set_write_timeout(Some(Duration::from_secs(1)))
        .map_err(|_| 2)?;
    drop(stream);
    Ok(socket)
}

#[no_mangle]
unsafe extern "C" fn axion_ws_open(
    url: *const c_char,
    path: *const c_char,
    seed: *const c_char,
    error: *mut i32,
) -> *mut Socket {
    // The C++ worker supplies live NUL-terminated strings and owns any handle returned.
    let result = (|| {
        let url = unsafe { CStr::from_ptr(url) }.to_str().map_err(|_| 1)?;
        let path = unsafe { CStr::from_ptr(path) }.to_str().map_err(|_| 1)?;
        let seed = unsafe { CStr::from_ptr(seed) }.to_str().map_err(|_| 1)?;
        if seed.len() != 64 || !seed.bytes().all(|c| c.is_ascii_hexdigit()) {
            return Err(3);
        }
        connect(url, Path::new(path), seed)
    })();
    match result {
        Ok(ws) => Box::into_raw(Box::new(ws)),
        Err(code) => {
            unsafe { *error = code };
            std::ptr::null_mut()
        }
    }
}

#[no_mangle]
unsafe extern "C" fn axion_ws_read(ws: *mut Socket, buf: *mut u8, cap: usize) -> i32 {
    let socket = unsafe { &mut *ws };
    match socket.read() {
        Ok(Message::Text(text)) if text.len() <= cap => {
            unsafe { std::ptr::copy_nonoverlapping(text.as_ptr(), buf, text.len()) };
            text.len() as i32
        }
        Ok(Message::Ping(_)) | Ok(Message::Pong(_)) => 0,
        Err(Error::Io(ref err))
            if matches!(err.kind(), ErrorKind::WouldBlock | ErrorKind::TimedOut) =>
        {
            0
        }
        _ => -1,
    }
}

#[no_mangle]
unsafe extern "C" fn axion_ws_send(ws: *mut Socket, buf: *const u8, len: usize) -> bool {
    let bytes = unsafe { std::slice::from_raw_parts(buf, len) };
    let Ok(text) = std::str::from_utf8(bytes) else {
        return false;
    };
    unsafe { &mut *ws }.send(Message::text(text)).is_ok()
}

#[no_mangle]
unsafe extern "C" fn axion_ws_close(ws: *mut Socket) {
    drop(unsafe { Box::from_raw(ws) });
}
