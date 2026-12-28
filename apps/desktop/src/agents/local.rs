//! The local MCP server for other agents (Claude Desktop, Cursor, Codex, or OpenCode set up by
//! hand): a private socket the app listens on while the person has it switched on, and the app's
//! own binary in MCP mode (`--mcp`), which a client starts as its stdio server and which relays to
//! that socket, opening the app when a call needs it.
//!
//! The socket is this user's only: on macOS and Linux a Unix socket in a 0700 folder of theirs,
//! each peer's user checked; on Windows a named pipe only this user can open, remote clients
//! refused, each client's user checked, and the bridge checking the pipe's server likewise (a
//! pipe name is global: another user could make it first). It exists only while switched on.

use super::live::{Live, tools};
use reader_mcp::stdio::Lines;
use reader_mcp::{Backend, Call, Info, Reply, Tool};
use serde_json::{Value, json};
use std::io::{BufRead, BufReader, Read, Write};
#[cfg(unix)]
use std::path::PathBuf;
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use rune::time::Instant;
use std::time::Duration;

static ON: AtomicBool = AtomicBool::new(false);
static NEWS: AtomicBool = AtomicBool::new(false);
static CONNECTIONS: AtomicU64 = AtomicU64::new(0);
/// The open connections' ends, to close them when switched off.
static OPEN: Mutex<Vec<(u64, Close)>> = Mutex::new(Vec::new());

/// Ends a connection from elsewhere.
type Close = Box<dyn Fn() + Send>;

pub fn news() -> bool {
    NEWS.swap(false, Ordering::Relaxed)
}

/// Agents connected now.
pub fn connected() -> usize {
    OPEN.lock().unwrap_or_else(|e| e.into_inner()).len()
}

pub fn enabled() -> bool {
    ON.load(Ordering::SeqCst)
}

fn changed() {
    NEWS.store(true, Ordering::Relaxed);
    crate::ocr::wake();
}

#[cfg(all(unix, feature = "scanner"))]
fn agents_state_dir(id: &str) -> Option<PathBuf> {
    reader_scan::lock::state_dir(id)?.parent().map(|p| p.join("agents"))
}

#[cfg(all(unix, not(feature = "scanner")))]
fn agents_state_dir(id: &str) -> Option<PathBuf> {
    if let Some(d) = crate::app::app_dirs() {
        return Some(d.cache().join("agents"));
    }
    std::env::var_os("XDG_STATE_HOME")
        .or_else(|| std::env::var_os("XDG_CACHE_HOME"))
        .filter(|d| !d.is_empty())
        .map(|d| PathBuf::from(d).join(id).join("agents"))
}

#[cfg(all(unix, feature = "scanner"))]
fn ensure_private_dir(dir: &std::path::Path) -> std::io::Result<()> {
    reader_scan::lock::private_dir(dir)
}

#[cfg(all(unix, not(feature = "scanner")))]
fn ensure_private_dir(dir: &std::path::Path) -> std::io::Result<()> {
    reader_core::private::dir(dir)
}

/// The folder the socket is in: this user's runtime folder on Linux, else the app's cache folder.
#[cfg(unix)]
pub fn socket_path() -> Option<PathBuf> {
    let id = crate::brand::BUNDLE_ID;
    let runtime = std::env::var_os("XDG_RUNTIME_DIR").filter(|d| !d.is_empty() && cfg!(target_os = "linux")).map(|d| PathBuf::from(d).join(id));
    let dir = runtime.or_else(|| agents_state_dir(id))?;
    Some(dir.join("mcp.sock"))
}

#[cfg(windows)]
pub fn pipe_name() -> String {
    let user = std::env::var("USERNAME").unwrap_or_default().chars().filter(|c| c.is_ascii_alphanumeric()).collect::<String>();
    format!(r"\\.\pipe\{}-mcp-{user}", crate::brand::BUNDLE_ID)
}

/// Listen, until [`stop`].
pub fn start() {
    if ON.swap(true, Ordering::SeqCst) {
        return;
    }
    let spawned = std::thread::Builder::new().name("mcp-local".into()).spawn(|| {
        if let Err(e) = listen() {
            tracing::warn!("the local MCP server can't listen: {e}");
            ON.store(false, Ordering::SeqCst);
        }
        changed();
    });
    if spawned.is_err() {
        ON.store(false, Ordering::SeqCst);
    }
    changed();
}

/// Stop listening, remove the socket and close every connection.
pub fn stop() {
    if !ON.swap(false, Ordering::SeqCst) {
        return;
    }
    #[cfg(target_env = "ohos")]
    ohos_http::stop();
    #[cfg(all(unix, not(target_env = "ohos")))]
    if let Some(p) = socket_path() {
        let _ = std::fs::remove_file(&p);
        // Wake the accept, which then sees it's off.
        let _ = std::os::unix::net::UnixStream::connect(&p);
    }
    #[cfg(windows)]
    {
        let _ = std::fs::OpenOptions::new().read(true).write(true).open(pipe_name());
    }
    for (_, close) in OPEN.lock().unwrap_or_else(|e| e.into_inner()).drain(..) {
        close();
    }
    changed();
}

#[cfg(target_env = "ohos")]
pub fn endpoint_url() -> Option<String> {
    ohos_http::endpoint_url()
}

#[cfg(target_env = "ohos")]
pub fn bearer_url() -> Option<String> {
    ohos_http::bearer_url()
}

#[cfg(target_env = "ohos")]
pub fn last_error() -> Option<String> {
    ohos_http::last_error()
}

#[cfg(target_env = "ohos")]
pub fn rotate_token() {
    ohos_http::rotate_token();
}

/// One connection: served as its own session, until it closes.
fn serve_one<R: std::io::Read, W: Write + Send>(reader: R, writer: W, close: Close) {
    let n = CONNECTIONS.fetch_add(1, Ordering::SeqCst) + 1;
    OPEN.lock().unwrap_or_else(|e| e.into_inner()).push((n, close));
    changed();
    let live = Live::local(n);
    reader_mcp::serve(&live, Lines::new(reader, writer), &reader_mcp::Limits::default());
    OPEN.lock().unwrap_or_else(|e| e.into_inner()).retain(|(k, _)| *k != n);
    changed();
}

#[cfg(target_env = "ohos")]
fn listen() -> std::io::Result<()> {
    ohos_http::listen()
}

#[cfg(all(unix, not(target_env = "ohos")))]
fn listen() -> std::io::Result<()> {
    use std::os::unix::fs::PermissionsExt;
    use std::os::unix::net::UnixListener;
    let path = socket_path().ok_or_else(|| std::io::Error::other("no folder for the socket"))?;
    let dir = path.parent().ok_or_else(|| std::io::Error::other("no folder for the socket"))?;
    ensure_private_dir(dir)?;
    // A socket left by a crash; anything else there isn't ours to replace.
    if let Ok(m) = std::fs::symlink_metadata(&path) {
        use std::os::unix::fs::FileTypeExt;
        if !m.file_type().is_socket() {
            return Err(std::io::Error::other(format!("{} isn't a socket", path.display())));
        }
        std::fs::remove_file(&path)?;
    }
    let listener = UnixListener::bind(&path)?;
    std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600))?;
    for stream in listener.incoming() {
        if !ON.load(Ordering::SeqCst) {
            break;
        }
        let Ok(stream) = stream else { continue };
        if !super::peer::peer_is_us(&stream) {
            tracing::warn!("refused a local MCP connection from another user");
            continue;
        }
        let Ok(reader) = stream.try_clone() else { continue };
        let Ok(closer) = stream.try_clone() else { continue };
        let _ = std::thread::Builder::new().name("mcp-local-conn".into()).spawn(move || {
            serve_one(reader, stream, Box::new(move || {
                let _ = closer.shutdown(std::net::Shutdown::Both);
            }))
        });
    }
    if socket_path().is_some_and(|p| p == path) {
        let _ = std::fs::remove_file(&path);
    }
    Ok(())
}

#[cfg(windows)]
fn listen() -> std::io::Result<()> {
    loop {
        let pipe = windows::Pipe::serve(&pipe_name())?;
        if !ON.load(Ordering::SeqCst) {
            break;
        }
        let Some(client) = pipe.client_pid() else { continue };
        if !super::peer::windows::same_user(client) {
            tracing::warn!("refused a local MCP connection from another user");
            continue;
        }
        let (reader, writer, closer) = pipe.into_ends();
        let _ = std::thread::Builder::new().name("mcp-local-conn".into()).spawn(move || serve_one(reader, writer, closer));
    }
    Ok(())
}

#[cfg(not(any(unix, windows)))]
fn listen() -> std::io::Result<()> {
    Err(std::io::Error::other("not on this system"))
}

// ---- HarmonyOS loopback Streamable HTTP transport ----

#[cfg(target_env = "ohos")]
mod ohos_http {
    use super::{CONNECTIONS, Live, ON, OPEN, changed};
    use reader_mcp::{Incoming, Limits, Outgoing, Received, Transport};
    use serde_json::{Value, json};
    use std::collections::HashMap;
    use std::io::{BufRead, BufReader, Read, Write};
    use std::net::{Ipv4Addr, SocketAddr, TcpListener, TcpStream};
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::mpsc::{self, Receiver, Sender};
    use std::sync::{Arc, LazyLock, Mutex};
    use std::time::{Duration, Instant};

    const STATE_PORT: &str = "agents.local.ohos_port";
    const STATE_TOKEN: &str = "agents.local.ohos_token";
    const MAX_HEAD: usize = 64 << 10;
    const MAX_SESSIONS: usize = 16;
    const SESSION_IDLE: Duration = Duration::from_secs(30 * 60);
    const CALL_TIMEOUT: Duration = Duration::from_secs(120);

    #[derive(Default)]
    struct HttpState {
        loaded: bool,
        saved_port: Option<u16>,
        active_port: Option<u16>,
        token: Option<String>,
        last_error: Option<String>,
    }

    static HTTP: LazyLock<Mutex<HttpState>> = LazyLock::new(|| Mutex::new(HttpState::default()));
    static SESSIONS: LazyLock<Mutex<HashMap<String, SessionHandle>>> = LazyLock::new(|| Mutex::new(HashMap::new()));

    struct SessionHandle {
        conn_id: u64,
        tx: Sender<String>,
        pending: Arc<Mutex<HashMap<String, Sender<String>>>>,
        alive: Arc<AtomicBool>,
        last_used: Instant,
    }

    struct ChannelRx {
        rx: Receiver<String>,
        max: usize,
        alive: Arc<AtomicBool>,
    }

    struct ChannelTx {
        pending: Arc<Mutex<HashMap<String, Sender<String>>>>,
        alive: Arc<AtomicBool>,
    }

    struct ChannelTransport {
        rx: Receiver<String>,
        pending: Arc<Mutex<HashMap<String, Sender<String>>>>,
        alive: Arc<AtomicBool>,
    }

    impl Transport for ChannelTransport {
        type Rx = ChannelRx;
        type Tx = ChannelTx;
        fn split(self, max_message: usize) -> (ChannelRx, ChannelTx) {
            (
                ChannelRx { rx: self.rx, max: max_message, alive: self.alive.clone() },
                ChannelTx { pending: self.pending, alive: self.alive },
            )
        }
    }

    impl Incoming for ChannelRx {
        fn recv(&mut self) -> Option<Received> {
            if !self.alive.load(Ordering::Acquire) {
                return None;
            }
            let msg = self.rx.recv().ok()?;
            if !self.alive.load(Ordering::Acquire) {
                return None;
            }
            if msg.len() > self.max {
                Some(Received::TooLong)
            } else {
                Some(Received::Message(msg))
            }
        }
    }

    impl Outgoing for ChannelTx {
        fn send(&self, msg: &str) -> bool {
            if !self.alive.load(Ordering::Acquire) {
                return false;
            }
            // Match JSON-RPC replies strictly by canonical `id`; ignore server-initiated requests
            // (e.g. `roots/list`) and notifications when answering a synchronous HTTP POST.
            if let Ok(v) = serde_json::from_str::<Value>(msg)
                && v.get("method").is_none()
                && let Some(id) = v.get("id")
            {
                let key = id.to_string();
                if let Some(waiter) = self.pending.lock().unwrap_or_else(|e| e.into_inner()).remove(&key) {
                    let _ = waiter.send(msg.to_string());
                }
            }
            true
        }
    }

    fn http_state() -> std::sync::MutexGuard<'static, HttpState> {
        let mut st = HTTP.lock().unwrap_or_else(|e| e.into_inner());
        if !st.loaded {
            let prefs = crate::config::state();
            st.saved_port = prefs.get::<u16>(STATE_PORT).filter(|&p| p > 0);
            st.token = prefs.get::<String>(STATE_TOKEN).filter(|t| t.len() >= 32);
            st.loaded = true;
        }
        st
    }

    fn random_hex(bytes: usize) -> std::io::Result<String> {
        let mut buf = vec![0u8; bytes];
        std::fs::File::open("/dev/urandom")?.read_exact(&mut buf)?;
        let mut out = String::with_capacity(bytes * 2);
        const HEX: &[u8; 16] = b"0123456789abcdef";
        for b in buf {
            out.push(HEX[(b >> 4) as usize] as char);
            out.push(HEX[(b & 0x0f) as usize] as char);
        }
        Ok(out)
    }

    fn ensure_token() -> std::io::Result<String> {
        if let Some(t) = http_state().token.clone() {
            return Ok(t);
        }
        let token = random_hex(32)?;
        if let Err(e) = crate::config::state().set(STATE_TOKEN, &token) {
            tracing::warn!("local mcp: can't save token: {e}");
        }
        http_state().token = Some(token.clone());
        Ok(token)
    }

    fn ct_eq(a: &[u8], b: &[u8]) -> bool {
        if a.len() != b.len() {
            return false;
        }
        let mut diff = 0u8;
        for (&x, &y) in a.iter().zip(b.iter()) {
            diff |= x ^ y;
        }
        diff == 0
    }

    pub(super) fn bearer_url() -> Option<String> {
        let port = http_state().active_port?;
        ON.load(Ordering::SeqCst).then(|| format!("http://127.0.0.1:{port}/mcp"))
    }

    pub(super) fn endpoint_url() -> Option<String> {
        let st = http_state();
        let port = st.active_port?;
        let token = st.token.as_ref()?;
        ON.load(Ordering::SeqCst).then(|| format!("http://127.0.0.1:{port}/mcp/{token}"))
    }

    pub(super) fn last_error() -> Option<String> {
        http_state().last_error.clone()
    }

    pub(super) fn rotate_token() {
        let token = match random_hex(32) {
            Ok(t) => t,
            Err(e) => {
                tracing::warn!("local mcp: failed to generate new token: {e}");
                http_state().last_error = Some(e.to_string());
                changed();
                return;
            }
        };
        if let Err(e) = crate::config::state().set(STATE_TOKEN, &token) {
            tracing::warn!("local mcp: can't save rotated token: {e}");
        }
        http_state().token = Some(token);
        close_all_sessions();
        tracing::info!("local mcp: rotated access token");
        changed();
    }

    fn close_session(sid: &str) {
        let removed = SESSIONS.lock().unwrap_or_else(|e| e.into_inner()).remove(sid);
        if let Some(h) = removed {
            h.alive.store(false, Ordering::Release);
            h.pending.lock().unwrap_or_else(|e| e.into_inner()).clear();
            let conn_id = h.conn_id;
            drop(h.tx);
            OPEN.lock().unwrap_or_else(|e| e.into_inner()).retain(|(k, _)| *k != conn_id);
            changed();
        }
    }

    fn close_all_sessions() {
        let all: Vec<SessionHandle> = SESSIONS.lock().unwrap_or_else(|e| e.into_inner()).drain().map(|(_, v)| v).collect();
        for h in all {
            h.alive.store(false, Ordering::Release);
            h.pending.lock().unwrap_or_else(|e| e.into_inner()).clear();
            let conn_id = h.conn_id;
            drop(h.tx);
            OPEN.lock().unwrap_or_else(|e| e.into_inner()).retain(|(k, _)| *k != conn_id);
        }
        changed();
    }

    fn prune_sessions() {
        let now = Instant::now();
        let stale: Vec<String> = SESSIONS
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .iter()
            .filter(|(_, h)| !h.alive.load(Ordering::Acquire) || now.duration_since(h.last_used) > SESSION_IDLE)
            .map(|(k, _)| k.clone())
            .collect();
        for sid in stale {
            close_session(&sid);
        }
    }

    fn create_session() -> std::io::Result<String> {
        prune_sessions();
        {
            let map = SESSIONS.lock().unwrap_or_else(|e| e.into_inner());
            if map.len() >= MAX_SESSIONS
                && let Some(oldest) = map.iter().min_by_key(|(_, h)| h.last_used).map(|(k, _)| k.clone())
            {
                drop(map);
                close_session(&oldest);
            }
        }
        let sid = random_hex(16)?;
        let conn_id = CONNECTIONS.fetch_add(1, Ordering::SeqCst) + 1;
        let (tx, rx) = mpsc::channel::<String>();
        let pending = Arc::new(Mutex::new(HashMap::new()));
        let alive = Arc::new(AtomicBool::new(true));
        let sid_close = sid.clone();
        OPEN.lock().unwrap_or_else(|e| e.into_inner()).push((conn_id, Box::new(move || close_session(&sid_close))));
        SESSIONS.lock().unwrap_or_else(|e| e.into_inner()).insert(
            sid.clone(),
            SessionHandle {
                conn_id,
                tx,
                pending: pending.clone(),
                alive: alive.clone(),
                last_used: Instant::now(),
            },
        );
        changed();
        let sid_thread = sid.clone();
        let spawned = std::thread::Builder::new().name("mcp-http-sess".into()).spawn(move || {
            let live = Live::local(conn_id);
            reader_mcp::serve(&live, ChannelTransport { rx, pending, alive }, &Limits::default());
            close_session(&sid_thread);
        });
        if let Err(e) = spawned {
            close_session(&sid);
            return Err(e);
        }
        Ok(sid)
    }

    fn bind_listener() -> std::io::Result<(TcpListener, u16)> {
        let preferred = http_state().saved_port;
        let listener = match preferred {
            Some(port) => match TcpListener::bind(SocketAddr::from((Ipv4Addr::LOCALHOST, port))) {
                Ok(l) => l,
                Err(e) => {
                    tracing::info!("local mcp: saved port {port} unavailable ({e}), picking a free port");
                    TcpListener::bind(SocketAddr::from((Ipv4Addr::LOCALHOST, 0)))?
                }
            },
            None => TcpListener::bind(SocketAddr::from((Ipv4Addr::LOCALHOST, 0)))?,
        };
        let port = listener.local_addr()?.port();
        if preferred != Some(port) {
            if let Err(e) = crate::config::state().set(STATE_PORT, &port) {
                tracing::warn!("local mcp: can't save port: {e}");
            }
            http_state().saved_port = Some(port);
        }
        Ok((listener, port))
    }

    pub(super) fn stop() {
        let port = http_state().active_port.take();
        if let Some(p) = port {
            let _ = TcpStream::connect_timeout(&SocketAddr::from((Ipv4Addr::LOCALHOST, p)), Duration::from_millis(250));
        }
        close_all_sessions();
        changed();
    }

    pub(super) fn listen() -> std::io::Result<()> {
        let token = match ensure_token() {
            Ok(t) => t,
            Err(e) => {
                http_state().last_error = Some(e.to_string());
                return Err(e);
            }
        };
        let (listener, port) = match bind_listener() {
            Ok(pair) => pair,
            Err(e) => {
                http_state().last_error = Some(e.to_string());
                return Err(e);
            }
        };
        {
            let mut st = http_state();
            st.active_port = Some(port);
            st.last_error = None;
        }
        tracing::info!("local mcp: listening on http://127.0.0.1:{port}/mcp");
        changed();
        for stream in listener.incoming() {
            if !ON.load(Ordering::SeqCst) {
                break;
            }
            let Ok(stream) = stream else { continue };
            let token = token.clone();
            let _ = std::thread::Builder::new().name("mcp-http-req".into()).spawn(move || {
                handle_conn(stream, port, &token);
            });
        }
        {
            let mut st = http_state();
            if st.active_port == Some(port) {
                st.active_port = None;
            }
        }
        close_all_sessions();
        changed();
        Ok(())
    }

    fn write_resp(mut stream: &TcpStream, status: &str, extra: &[(&str, &str)], content_type: Option<&str>, body: &[u8]) {
        let mut head = format!("HTTP/1.1 {status}\r\nConnection: close\r\nContent-Length: {}\r\n", body.len());
        if let Some(ct) = content_type {
            head.push_str(&format!("Content-Type: {ct}\r\n"));
        }
        for (k, v) in extra {
            head.push_str(&format!("{k}: {v}\r\n"));
        }
        head.push_str("\r\n");
        let _ = stream.write_all(head.as_bytes());
        if !body.is_empty() {
            let _ = stream.write_all(body);
        }
        let _ = stream.flush();
    }

    fn read_line_capped(reader: &mut BufReader<TcpStream>, limit: usize) -> std::io::Result<String> {
        let mut buf = Vec::new();
        let n = reader.by_ref().take((limit + 1) as u64).read_until(b'\n', &mut buf)?;
        if n == 0 {
            return Ok(String::new());
        }
        if buf.len() > limit {
            return Err(std::io::Error::new(std::io::ErrorKind::InvalidData, "header too large"));
        }
        String::from_utf8(buf).map_err(|e| std::io::Error::new(std::io::ErrorKind::InvalidData, e))
    }

    fn read_chunked(reader: &mut BufReader<TcpStream>, max_len: usize) -> Result<Vec<u8>, &'static str> {
        let mut out = Vec::new();
        loop {
            let line = read_line_capped(reader, 1024).map_err(|_| "400 Bad Request")?;
            let size_hex = line.trim().split(';').next().unwrap_or("").trim();
            let size = usize::from_str_radix(size_hex, 16).map_err(|_| "400 Bad Request")?;
            if size == 0 {
                // Consume trailing headers until blank line.
                loop {
                    let tr = read_line_capped(reader, 4096).map_err(|_| "400 Bad Request")?;
                    if tr.is_empty() || tr == "\r\n" || tr == "\n" {
                        break;
                    }
                }
                return Ok(out);
            }
            if out.len().saturating_add(size) > max_len {
                return Err("413 Payload Too Large");
            }
            let start = out.len();
            out.resize(start + size, 0);
            reader.read_exact(&mut out[start..]).map_err(|_| "400 Bad Request")?;
            let mut crlf = [0u8; 2];
            reader.read_exact(&mut crlf).map_err(|_| "400 Bad Request")?;
        }
    }

    fn host_allowed(host: &str, port: u16) -> bool {
        let h = host.trim().to_ascii_lowercase();
        h == format!("127.0.0.1:{port}") || h == format!("localhost:{port}")
    }

    fn handle_conn(stream: TcpStream, port: u16, fallback_token: &str) {
        let _ = stream.set_read_timeout(Some(Duration::from_secs(10)));
        let _ = stream.set_write_timeout(Some(Duration::from_secs(15)));
        let _ = stream.set_nodelay(true);
        let Ok(cloned) = stream.try_clone() else { return };
        let mut reader = BufReader::new(cloned);

        let Ok(req_line) = read_line_capped(&mut reader, 8192) else {
            write_resp(&stream, "400 Bad Request", &[], Some("text/plain"), b"bad request");
            return;
        };
        let mut parts = req_line.split_whitespace();
        let (Some(method), Some(target), Some(_ver)) = (parts.next(), parts.next(), parts.next()) else {
            return;
        };
        let path = target.split('?').next().unwrap_or(target);

        let mut total_head = req_line.len();
        let mut headers: Vec<(String, String)> = Vec::new();
        loop {
            let Ok(line) = read_line_capped(&mut reader, 16384) else {
                write_resp(&stream, "400 Bad Request", &[], Some("text/plain"), b"bad header");
                return;
            };
            total_head += line.len();
            if total_head > MAX_HEAD {
                write_resp(&stream, "431 Request Header Fields Too Large", &[], Some("text/plain"), b"headers too large");
                return;
            }
            if line.is_empty() || line == "\r\n" || line == "\n" {
                break;
            }
            if let Some((k, v)) = line.split_once(':') {
                headers.push((k.trim().to_ascii_lowercase(), v.trim().to_string()));
            }
        }
        let header = |name: &str| headers.iter().find(|(k, _)| k == name).map(|(_, v)| v.as_str());

        if !header("host").is_some_and(|h| host_allowed(h, port)) {
            write_resp(&stream, "403 Forbidden", &[], Some("text/plain"), b"forbidden host");
            return;
        }
        if header("origin").is_some_and(|o| !o.trim().is_empty()) {
            write_resp(&stream, "403 Forbidden", &[], Some("text/plain"), b"browser origins refused");
            return;
        }

        let current_token = http_state().token.clone().unwrap_or_else(|| fallback_token.to_string());
        let authed = if path == "/mcp" || path == "/mcp/" {
            header("authorization")
                .and_then(|a| a.strip_prefix("Bearer ").or_else(|| a.strip_prefix("bearer ")))
                .is_some_and(|t| ct_eq(t.trim().as_bytes(), current_token.as_bytes()))
        } else if let Some(rest) = path.strip_prefix("/mcp/") {
            let path_tok = rest.trim_end_matches('/');
            !path_tok.is_empty() && ct_eq(path_tok.as_bytes(), current_token.as_bytes())
        } else {
            write_resp(&stream, "404 Not Found", &[], Some("text/plain"), b"not found");
            return;
        };
        if !authed {
            write_resp(&stream, "401 Unauthorized", &[("WWW-Authenticate", "Bearer")], Some("text/plain"), b"unauthorized");
            return;
        }

        match method {
            "DELETE" => {
                if let Some(sid) = header("mcp-session-id") {
                    if SESSIONS.lock().unwrap_or_else(|e| e.into_inner()).contains_key(sid) {
                        close_session(sid);
                        write_resp(&stream, "204 No Content", &[], None, b"");
                    } else {
                        write_resp(&stream, "404 Not Found", &[], Some("text/plain"), b"session not found");
                    }
                } else {
                    write_resp(&stream, "400 Bad Request", &[], Some("text/plain"), b"missing Mcp-Session-Id");
                }
                return;
            }
            "GET" | "HEAD" | "OPTIONS" => {
                write_resp(&stream, "405 Method Not Allowed", &[("Allow", "POST, DELETE")], Some("text/plain"), b"method not allowed");
                return;
            }
            "POST" => {}
            _ => {
                write_resp(&stream, "405 Method Not Allowed", &[("Allow", "POST, DELETE")], Some("text/plain"), b"method not allowed");
                return;
            }
        }

        if header("expect").is_some_and(|e| e.eq_ignore_ascii_case("100-continue")) {
            let mut s = &stream;
            let _ = s.write_all(b"HTTP/1.1 100 Continue\r\n\r\n");
            let _ = s.flush();
        }

        let max_msg = Limits::default().max_message;
        let body = if header("transfer-encoding").is_some_and(|te| te.to_ascii_lowercase().contains("chunked")) {
            match read_chunked(&mut reader, max_msg) {
                Ok(b) => b,
                Err(status) => {
                    write_resp(&stream, status, &[], Some("text/plain"), b"invalid body");
                    return;
                }
            }
        } else {
            let len = match header("content-length").and_then(|v| v.parse::<usize>().ok()) {
                Some(n) => n,
                None => {
                    write_resp(&stream, "411 Length Required", &[], Some("text/plain"), b"length required");
                    return;
                }
            };
            if len > max_msg {
                write_resp(&stream, "413 Payload Too Large", &[], Some("text/plain"), b"body too large");
                return;
            }
            let mut b = vec![0u8; len];
            if len > 0 && reader.read_exact(&mut b).is_err() {
                write_resp(&stream, "400 Bad Request", &[], Some("text/plain"), b"incomplete body");
                return;
            }
            b
        };

        let parsed: Value = match serde_json::from_slice(&body) {
            Ok(v) => v,
            Err(e) => {
                let err = json!({"jsonrpc": "2.0", "id": null, "error": {"code": -32700, "message": format!("parse error: {e}")}}).to_string();
                write_resp(&stream, "400 Bad Request", &[], Some("application/json; charset=utf-8"), err.as_bytes());
                return;
            }
        };

        let incoming_sid = header("mcp-session-id").map(str::to_string);
        let sid = if let Some(existing) = incoming_sid {
            let alive = {
                let mut map = SESSIONS.lock().unwrap_or_else(|e| e.into_inner());
                if let Some(h) = map.get_mut(&existing) {
                    if h.alive.load(Ordering::Acquire) {
                        h.last_used = Instant::now();
                        true
                    } else {
                        false
                    }
                } else {
                    false
                }
            };
            if !alive {
                write_resp(&stream, "404 Not Found", &[], Some("text/plain"), b"session not found");
                return;
            }
            existing
        } else {
            match create_session() {
                Ok(s) => s,
                Err(e) => {
                    let err = json!({"jsonrpc": "2.0", "id": null, "error": {"code": -32603, "message": e.to_string()}}).to_string();
                    write_resp(&stream, "500 Internal Server Error", &[], Some("application/json; charset=utf-8"), err.as_bytes());
                    return;
                }
            }
        };

        let session_hdr = [("Mcp-Session-Id", sid.as_str())];
        match parsed {
            Value::Object(_) => match dispatch_one(&sid, parsed) {
                Ok(Some(reply_json)) => {
                    write_resp(&stream, "200 OK", &session_hdr, Some("application/json; charset=utf-8"), reply_json.as_bytes());
                }
                Ok(None) => {
                    write_resp(&stream, "202 Accepted", &session_hdr, None, b"");
                }
                Err((status, msg)) => {
                    write_resp(&stream, status, &session_hdr, Some("text/plain"), msg.as_bytes());
                }
            },
            Value::Array(items) => {
                let mut replies = Vec::new();
                for item in items {
                    match dispatch_one(&sid, item) {
                        Ok(Some(r)) => {
                            if let Ok(v) = serde_json::from_str::<Value>(&r) {
                                replies.push(v);
                            }
                        }
                        Ok(None) => {}
                        Err((status, msg)) => {
                            write_resp(&stream, status, &session_hdr, Some("text/plain"), msg.as_bytes());
                            return;
                        }
                    }
                }
                if replies.is_empty() {
                    write_resp(&stream, "202 Accepted", &session_hdr, None, b"");
                } else {
                    let out = Value::Array(replies).to_string();
                    write_resp(&stream, "200 OK", &session_hdr, Some("application/json; charset=utf-8"), out.as_bytes());
                }
            }
            _ => {
                let err = json!({"jsonrpc": "2.0", "id": null, "error": {"code": -32600, "message": "invalid request"}}).to_string();
                write_resp(&stream, "400 Bad Request", &session_hdr, Some("application/json; charset=utf-8"), err.as_bytes());
            }
        }
    }

    fn dispatch_one(sid: &str, msg: Value) -> Result<Option<String>, (&'static str, &'static str)> {
        let method = msg.get("method").and_then(Value::as_str).unwrap_or("");
        let waiter_key = msg.get("id").filter(|_| !method.is_empty()).map(Value::to_string);
        let (tx, pending, reply_rx) = {
            let mut map = SESSIONS.lock().unwrap_or_else(|e| e.into_inner());
            let Some(h) = map.get_mut(sid) else { return Err(("404 Not Found", "session not found")) };
            h.last_used = Instant::now();
            let reply_rx = waiter_key.as_ref().map(|k| {
                let (rtx, rrx) = mpsc::channel::<String>();
                h.pending.lock().unwrap_or_else(|e| e.into_inner()).insert(k.clone(), rtx);
                rrx
            });
            (h.tx.clone(), h.pending.clone(), reply_rx)
        };
        if tx.send(msg.to_string()).is_err() {
            if let Some(k) = waiter_key {
                pending.lock().unwrap_or_else(|e| e.into_inner()).remove(&k);
            }
            close_session(sid);
            return Err(("503 Service Unavailable", "session closed"));
        }
        let Some(rx) = reply_rx else {
            return Ok(None);
        };
        match rx.recv_timeout(CALL_TIMEOUT) {
            Ok(reply) => Ok(Some(reply)),
            Err(_) => {
                if let Some(k) = waiter_key {
                    pending.lock().unwrap_or_else(|e| e.into_inner()).remove(&k);
                }
                Err(("504 Gateway Timeout", "request timed out"))
            }
        }
    }
}

// ---- The bridge (`--mcp`) ----

/// Waiting for the app to open and listen, before a call is answered with why not.
const LAUNCH_WAIT: Duration = Duration::from_secs(20);

/// The tools while the server is off: listed, so the client shows them, and each call says how
/// to switch it on.
struct Off;

impl Backend for Off {
    fn info(&self) -> Info {
        Live::local(0).info()
    }
    fn tools(&self) -> Vec<Tool> {
        tools()
    }
    fn call(&self, _call: &Call) -> Reply {
        Reply::text(reader_i18n::t::agents_local_off_error(crate::brand::NAME)).failed()
    }
}

/// `--mcp`: a stdio MCP server for an agent app, relaying to the running app. It answers
/// `initialize` and `tools/list` itself, so starting the agent app doesn't open this one; the
/// first call connects (opening the app if it isn't running) and from then on every message goes
/// through. Returns the process's exit code.
pub fn bridge() -> i32 {
    crate::i18n::init();
    if !super::pref(super::PREF_LOCAL) {
        reader_mcp::serve(&Off, reader_mcp::stdio::stdio(), &reader_mcp::Limits::default());
        return 0;
    }
    relay(std::io::stdin().lock(), std::sync::Arc::new(Mutex::new(std::io::stdout())))
}

/// The bridge between `input` and `out`. Until the app is reached every request is answered here
/// as [`reader_mcp::serve`] answers it once it is: a request left unanswered (a client's
/// `resources/list` on connecting) held that client until its own timeout, minutes later.
fn relay<W: Write + Send + 'static>(input: impl Read, out: std::sync::Arc<Mutex<W>>) -> i32 {
    let say = |out: &Mutex<W>, v: &Value| {
        let mut o = out.lock().unwrap_or_else(|e| e.into_inner());
        let _ = writeln!(o, "{v}");
        let _ = o.flush();
    };
    let mut init: Option<Value> = None;
    let mut app: Option<Box<dyn Write + Send>> = None;
    let max = reader_mcp::Limits::default().max_message;
    let mut stdin = BufReader::new(input);
    loop {
        let mut line = String::new();
        match (&mut stdin).take(max as u64 + 1).read_line(&mut line) {
            Ok(0) | Err(_) => return 0,
            Ok(_) => {}
        }
        if line.len() > max {
            say(&out, &json!({"jsonrpc": "2.0", "id": null, "error": {"code": -32600, "message": format!("a message over {max} bytes")}}));
            // The rest of the line.
            let _ = stdin.read_line(&mut String::new());
            continue;
        }
        if let Some(w) = &mut app {
            if w.write_all(line.as_bytes()).and_then(|()| w.flush()).is_err() {
                // The app went; its calls can't be answered: the client starts this again.
                return 0;
            }
            continue;
        }
        if line.trim().is_empty() {
            continue;
        }
        let msg = match serde_json::from_str::<Value>(&line) {
            Ok(v) => v,
            Err(e) => {
                say(&out, &json!({"jsonrpc": "2.0", "id": null, "error": {"code": -32700, "message": format!("parse error: {e}")}}));
                continue;
            }
        };
        let method = msg["method"].as_str().unwrap_or("");
        // A notification, or a reply when nothing was asked: nothing to answer.
        let Some(id) = msg.get("id").cloned().filter(|_| !method.is_empty()) else { continue };
        let reply = |result: Value| json!({"jsonrpc": "2.0", "id": id, "result": result});
        match method {
            "initialize" => {
                let info = Live::local(0).info();
                let version = msg["params"]["protocolVersion"].as_str().unwrap_or("2025-06-18").to_string();
                say(&out, &reply(json!({"protocolVersion": version, "capabilities": {"tools": {"listChanged": false}}, "serverInfo": {"name": info.name, "version": info.version}, "instructions": info.instructions})));
                init = Some(msg);
            }
            "ping" => say(&out, &reply(json!({}))),
            "tools/list" => {
                let tools: Vec<Value> = tools().into_iter().map(|t| json!({"name": t.name, "description": t.description, "inputSchema": t.input_schema, "annotations": t.annotations})).collect();
                say(&out, &reply(json!({"tools": tools})));
            }
            "tools/call" => match connect() {
                Ok((reader, mut writer)) => {
                    // The app hears the client's initialize first (its name, its roots), and its
                    // answer to that is ours already: dropped.
                    if let Some(mut i) = init.take() {
                        i["id"] = json!("bridge-initialize");
                        let _ = writeln!(writer, "{i}");
                        let _ = writeln!(writer, "{}", json!({"jsonrpc": "2.0", "method": "notifications/initialized"}));
                    }
                    let _ = writer.write_all(line.as_bytes());
                    let _ = writer.flush();
                    let out = out.clone();
                    std::thread::spawn(move || {
                        for l in BufReader::new(reader).lines() {
                            let Ok(l) = l else { break };
                            if l.contains("\"bridge-initialize\"") && serde_json::from_str::<Value>(&l).is_ok_and(|v| v["id"] == "bridge-initialize") {
                                continue;
                            }
                            let mut o = out.lock().unwrap_or_else(|e| e.into_inner());
                            let _ = writeln!(o, "{l}");
                            let _ = o.flush();
                        }
                        // The app closed the connection (switched off, quit).
                        std::process::exit(0);
                    });
                    app = Some(writer);
                }
                Err(why) => say(&out, &reply(Reply::text(why).failed().into_value())),
            },
            "resources/list" => say(&out, &reply(json!({"resources": []}))),
            "prompts/list" => say(&out, &reply(json!({"prompts": []}))),
            other => say(&out, &json!({"jsonrpc": "2.0", "id": id, "error": {"code": -32601, "message": format!("method not found: {other}")}})),
        }
    }
}

type Ends = (Box<dyn std::io::Read + Send>, Box<dyn Write + Send>);

/// The app's socket, opening the app if it isn't running.
fn connect() -> Result<Ends, String> {
    if let Some(ends) = try_connect() {
        return Ok(ends);
    }
    if !super::pref(super::PREF_LOCAL) {
        return Err(reader_i18n::t::agents_local_off_error(crate::brand::NAME).to_string());
    }
    launch()?;
    let start = Instant::now();
    while start.elapsed() < LAUNCH_WAIT {
        std::thread::sleep(Duration::from_millis(150));
        if let Some(ends) = try_connect() {
            return Ok(ends);
        }
    }
    Err(reader_i18n::t::agents_local_not_listening(crate::brand::NAME).to_string())
}

#[cfg(unix)]
fn try_connect() -> Option<Ends> {
    let s = std::os::unix::net::UnixStream::connect(socket_path()?).ok()?;
    // The folder is this user's (0700), so only this user can have made the socket; checked anyway.
    if !super::peer::peer_is_us(&s) {
        return None;
    }
    Some((Box::new(s.try_clone().ok()?), Box::new(s)))
}

#[cfg(windows)]
fn try_connect() -> Option<Ends> {
    use std::os::windows::fs::OpenOptionsExt;
    let f = std::fs::OpenOptions::new().read(true).write(true).custom_flags(windows_sys::Win32::Storage::FileSystem::FILE_FLAG_OVERLAPPED).open(pipe_name()).ok()?;
    if !windows::server_is_us(&f) {
        return None;
    }
    let (reader, writer) = windows::ends(f);
    Some((Box::new(reader), Box::new(writer)))
}

#[cfg(not(any(unix, windows)))]
fn try_connect() -> Option<Ends> {
    None
}

/// Open the app, as if from the Dock or the start menu: its bundle on macOS, else this binary,
/// detached, so it outlives the agent app that started the bridge.
fn launch() -> Result<(), String> {
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    #[cfg(target_os = "macos")]
    {
        if let Some(bundle) = exe.ancestors().find(|p| p.extension().is_some_and(|e| e == "app")) {
            return std::process::Command::new("/usr/bin/open").arg("-g").arg(bundle).status().map_err(|e| e.to_string()).map(|_| ());
        }
    }
    let mut c = std::process::Command::new(exe);
    c.stdin(std::process::Stdio::null()).stdout(std::process::Stdio::null()).stderr(std::process::Stdio::null());
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        // Its own session: the agent app ending the bridge doesn't end the app.
        // SAFETY: setsid is async-signal-safe.
        unsafe {
            c.pre_exec(|| {
                libc::setsid();
                Ok(())
            });
        }
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const DETACHED_PROCESS: u32 = 0x0000_0008;
        const CREATE_NEW_PROCESS_GROUP: u32 = 0x0000_0200;
        c.creation_flags(DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP);
    }
    c.spawn().map(|_| ()).map_err(|e| e.to_string())
}

#[cfg(windows)]
mod windows {
    use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
    use std::sync::Arc;
    use windows_sys::Win32::Foundation::{CloseHandle, ERROR_BROKEN_PIPE, ERROR_IO_PENDING, ERROR_OPERATION_ABORTED, ERROR_PIPE_CONNECTED, ERROR_PIPE_NOT_CONNECTED, GetLastError, HANDLE, INVALID_HANDLE_VALUE, LocalFree};
    use windows_sys::Win32::Security::Authorization::{ConvertStringSecurityDescriptorToSecurityDescriptorW, SDDL_REVISION_1};
    use windows_sys::Win32::Security::SECURITY_ATTRIBUTES;
    use windows_sys::Win32::Storage::FileSystem::{FILE_FLAG_OVERLAPPED, PIPE_ACCESS_DUPLEX, ReadFile, WriteFile};
    use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};
    use windows_sys::Win32::System::Pipes::{ConnectNamedPipe, CreateNamedPipeW, DisconnectNamedPipe, GetNamedPipeClientProcessId, GetNamedPipeServerProcessId, PIPE_READMODE_BYTE, PIPE_REJECT_REMOTE_CLIENTS, PIPE_TYPE_BYTE, PIPE_UNLIMITED_INSTANCES, PIPE_WAIT};
    use windows_sys::Win32::System::Threading::CreateEventW;

    pub struct Pipe(Arc<OwnedHandle>);

    /// Reads or writes on a pipe opened for overlapped I/O, each waiting for its own completion.
    /// Windows serializes synchronous I/O on a handle: a read blocked waiting for the client held
    /// up every reply the workers wrote, so no call was ever answered.
    pub struct Io(Arc<OwnedHandle>);

    impl Io {
        fn run(&self, start: impl FnOnce(HANDLE, *mut OVERLAPPED) -> i32) -> std::io::Result<usize> {
            // SAFETY: a manual-reset event, closed below; the OVERLAPPED lives until the I/O is done
            // (GetOverlappedResult waits for it).
            unsafe {
                let event = CreateEventW(std::ptr::null(), 1, 0, std::ptr::null());
                if event.is_null() {
                    return Err(std::io::Error::last_os_error());
                }
                let mut ov: OVERLAPPED = std::mem::zeroed();
                ov.hEvent = event;
                let h = self.0.as_raw_handle() as HANDLE;
                let mut n = 0u32;
                let started = start(h, &mut ov) != 0 || GetLastError() == ERROR_IO_PENDING;
                let r = if started && GetOverlappedResult(h, &ov, &mut n, 1) != 0 { Ok(n as usize) } else { Err(std::io::Error::last_os_error()) };
                CloseHandle(event);
                r
            }
        }
    }

    impl std::io::Read for Io {
        fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
            let len = buf.len().min(u32::MAX as usize) as u32;
            // SAFETY: buf outlives the read (run waits for it).
            match self.run(|h, ov| unsafe { ReadFile(h, buf.as_mut_ptr(), len, std::ptr::null_mut(), ov) }) {
                // The other end closed, or this one was switched off.
                Err(e) if [ERROR_BROKEN_PIPE, ERROR_PIPE_NOT_CONNECTED, ERROR_OPERATION_ABORTED].map(|c| c as i32).contains(&e.raw_os_error().unwrap_or(0)) => Ok(0),
                r => r,
            }
        }
    }

    impl std::io::Write for Io {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            let len = buf.len().min(u32::MAX as usize) as u32;
            // SAFETY: buf outlives the write (run waits for it).
            self.run(|h, ov| unsafe { WriteFile(h, buf.as_ptr(), len, std::ptr::null_mut(), ov) })
        }
        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }

    /// The bridge's ends of a pipe it opened with FILE_FLAG_OVERLAPPED.
    pub fn ends(f: std::fs::File) -> (Io, Io) {
        let h = Arc::new(OwnedHandle::from(f));
        (Io(h.clone()), Io(h))
    }

    fn wide(s: &str) -> Vec<u16> {
        s.encode_utf16().chain(std::iter::once(0)).collect()
    }

    impl Pipe {
        /// One instance of the pipe, waiting for a client: only its owner (this user) may open it.
        pub fn serve(name: &str) -> std::io::Result<Pipe> {
            let mut sd = std::ptr::null_mut();
            // Protected, full access for the owner only.
            let sddl = wide("D:P(A;;GA;;;OW)");
            // SAFETY: sd receives a descriptor freed below.
            if unsafe { ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.as_ptr(), SDDL_REVISION_1, &mut sd, std::ptr::null_mut()) } == 0 {
                return Err(std::io::Error::last_os_error());
            }
            let sa = SECURITY_ATTRIBUTES { nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32, lpSecurityDescriptor: sd, bInheritHandle: 0 };
            let name = wide(name);
            // SAFETY: the name and attributes outlive the call.
            let h = unsafe { CreateNamedPipeW(name.as_ptr(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, PIPE_UNLIMITED_INSTANCES, 64 << 10, 64 << 10, 0, &sa) };
            unsafe { LocalFree(sd) };
            if h == INVALID_HANDLE_VALUE {
                return Err(std::io::Error::last_os_error());
            }
            // SAFETY: a pipe handle we own.
            let pipe = Pipe(Arc::new(unsafe { OwnedHandle::from_raw_handle(h) }));
            // SAFETY: the pipe's handle, alive while the wait lasts.
            match Io(pipe.0.clone()).run(|h, ov| unsafe { ConnectNamedPipe(h, ov) }) {
                // The client connected between the create and the connect.
                Err(e) if e.raw_os_error() == Some(ERROR_PIPE_CONNECTED as i32) => Ok(pipe),
                Err(e) => Err(e),
                Ok(_) => Ok(pipe),
            }
        }

        pub fn client_pid(&self) -> Option<u32> {
            let mut pid = 0u32;
            (unsafe { GetNamedPipeClientProcessId(self.0.as_raw_handle() as HANDLE, &mut pid) } != 0).then_some(pid)
        }

        /// Its reader, its writer, and what ends the connection when switched off: the read waiting
        /// is cancelled (the session ends) and the client disconnected.
        pub fn into_ends(self) -> (Io, Io, super::Close) {
            let closer = self.0.clone();
            let close: super::Close = Box::new(move || {
                let h = closer.as_raw_handle() as HANDLE;
                // SAFETY: the pipe's handle, kept alive by this closure.
                unsafe {
                    CancelIoEx(h, std::ptr::null());
                    DisconnectNamedPipe(h);
                }
            });
            (Io(self.0.clone()), Io(self.0), close)
        }
    }

    /// Whether the pipe's server (the app) runs as this user.
    pub fn server_is_us(f: &std::fs::File) -> bool {
        let mut pid = 0u32;
        (unsafe { GetNamedPipeServerProcessId(f.as_raw_handle() as HANDLE, &mut pid) } != 0) && crate::agents::peer::windows::same_user(pid)
    }
}

#[cfg(test)]
mod tests {
    // Security proofs: the socket is reached only through a folder of this user's own, and a
    // message too big to hold is refused without taking the server down.

    /// A folder another user could enter isn't used as it is: it's made this user's only first.
    #[cfg(unix)]
    #[test]
    fn socket_folder_is_this_users_only() {
        use std::os::unix::fs::PermissionsExt;
        let dir = std::env::temp_dir().join(format!("reader-mcp-dir-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::set_permissions(&dir, std::fs::Permissions::from_mode(0o777)).unwrap();
        super::ensure_private_dir(&dir).unwrap();
        assert_eq!(std::fs::metadata(&dir).unwrap().permissions().mode() & 0o777, 0o700);
        // A link planted where the folder goes is refused.
        let link = std::env::temp_dir().join(format!("reader-mcp-link-{}", std::process::id()));
        let _ = std::fs::remove_file(&link);
        std::os::unix::fs::symlink(&dir, &link).unwrap();
        assert!(super::ensure_private_dir(&link).is_err());
        let _ = std::fs::remove_file(&link);
        let _ = std::fs::remove_dir_all(&dir);
    }

    /// An oversized message is answered with an error, and the next one is served.
    #[test]
    fn oversized_input_is_bounded() {
        use reader_mcp::{Backend, Call, Info, Limits, Reply, Tool};
        struct Echo;
        impl Backend for Echo {
            fn info(&self) -> Info {
                Info { name: "t".into(), version: "1".into(), instructions: String::new() }
            }
            fn tools(&self) -> Vec<Tool> {
                Vec::new()
            }
            fn call(&self, _: &Call) -> Reply {
                Reply::text(String::new())
            }
        }
        let huge = format!("{{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"params\":{{\"x\":\"{}\"}}}}\n", "a".repeat(2 << 20));
        let input = format!("{huge}{}\n", serde_json::json!({"jsonrpc": "2.0", "id": 2, "method": "ping"}));
        let mut out = Vec::new();
        reader_mcp::serve(&Echo, reader_mcp::stdio::Lines::new(input.as_bytes(), &mut out), &Limits { max_message: 1 << 20, ..Limits::default() });
        let replies: Vec<serde_json::Value> = String::from_utf8(out).unwrap().lines().map(|l| serde_json::from_str(l).unwrap()).collect();
        assert_eq!(replies.len(), 2, "{replies:?}");
        assert_eq!(replies[0]["error"]["code"], -32600, "the oversized message: {}", replies[0]);
        assert_eq!(replies[1]["id"], 2, "the server went on");
    }

    /// Every request is answered and no notification is, both by the bridge before it reaches the
    /// app and by the app once it has: a client asking `resources/list` on connecting waited for
    /// its own timeout (#396).
    #[test]
    fn bridge_answers_every_request() {
        use super::Live;
        use reader_mcp::Backend;
        use serde_json::{Value, json};
        let input = [
            json!({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-06-18", "capabilities": {}}}),
            json!({"jsonrpc": "2.0", "method": "notifications/initialized"}),
            json!({"jsonrpc": "2.0", "id": 2, "method": "ping"}),
            json!({"jsonrpc": "2.0", "id": 3, "method": "tools/list"}),
            json!({"jsonrpc": "2.0", "id": 4, "method": "resources/list"}),
            json!({"jsonrpc": "2.0", "id": "p", "method": "prompts/list"}),
            json!({"jsonrpc": "2.0", "id": 6, "method": "resources/templates/list"}),
            json!({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": 2}}),
            json!({"jsonrpc": "2.0", "method": "no/such"}),
            json!({"jsonrpc": "2.0", "id": 7, "method": "no/such"}),
        ]
        .map(|m| format!("{m}\n"))
        .concat();
        let info = Live::local(0).info();
        let tools: Vec<Value> = super::tools().into_iter().map(|t| json!({"name": t.name, "description": t.description, "inputSchema": t.input_schema, "annotations": t.annotations})).collect();
        let want = [
            json!({"jsonrpc": "2.0", "id": 1, "result": {"protocolVersion": "2025-06-18", "capabilities": {"tools": {"listChanged": false}}, "serverInfo": {"name": info.name, "version": info.version}, "instructions": info.instructions}}),
            json!({"jsonrpc": "2.0", "id": 2, "result": {}}),
            json!({"jsonrpc": "2.0", "id": 3, "result": {"tools": tools}}),
            json!({"jsonrpc": "2.0", "id": 4, "result": {"resources": []}}),
            json!({"jsonrpc": "2.0", "id": "p", "result": {"prompts": []}}),
            json!({"jsonrpc": "2.0", "id": 6, "error": {"code": -32601, "message": "method not found: resources/templates/list"}}),
            json!({"jsonrpc": "2.0", "id": 7, "error": {"code": -32601, "message": "method not found: no/such"}}),
        ];
        let replies = |out: &[u8]| -> Vec<Value> { std::str::from_utf8(out).unwrap().lines().map(|l| serde_json::from_str(l).unwrap()).collect() };

        // The bridge, before any call has made it reach the app.
        let out = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        assert_eq!(super::relay(input.as_bytes(), out.clone()), 0);
        assert_eq!(replies(&out.lock().unwrap()), want, "the bridge");

        // The app, which the bridge relays every message to once it has reached it.
        let mut out = Vec::new();
        reader_mcp::serve(&Live::local(1), reader_mcp::stdio::Lines::new(input.as_bytes(), &mut out), &reader_mcp::Limits::default());
        assert_eq!(replies(&out), want, "the app");
    }
}
