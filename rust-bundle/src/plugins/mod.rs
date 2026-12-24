use async_trait::async_trait;
use hyper::{Body, Request, Response, header::HeaderValue};
use serde_json::Value;
use std::any::Any;
use std::collections::HashMap;

pub mod manager;
pub mod webdav;
pub mod zip_mount;
pub mod static_file;
pub mod asset_mount;
pub mod upload;
pub mod buffer_upload;
pub mod rewrite;
pub mod websocket;

pub enum PluginAction {
    Handled(Response<Body>),
    PassThrough(Request<Body>),
}

#[async_trait]
pub trait Plugin: Send + Sync {
    /// Plugin identifier.
    fn name(&self) -> &str;
    
    /// Initialize or update plugin configuration.
    fn on_load(&self, config: &Value) -> Result<(), anyhow::Error>;
    
    /// Return whether this plugin should handle the request.
    fn should_handle(&self, req: &Request<Body>) -> bool;
    
    /// Process the request, either returning a response or passing it through.
    async fn handle_request(&self, req: Request<Body>) -> Result<PluginAction, anyhow::Error>;

    /// Allow downcasting for plugin-specific functionality.
    fn as_any(&self) -> &dyn Any;
}

/// Encode a filename for HTTP header transport: keep as-is when readable via
/// `HeaderValue::to_str()`, otherwise percent-encode.
///
/// Note: `HeaderValue::from_str` accepts obs-text (0x80-0xFF), but downstream
/// header collection uses `to_str()`, which fails on obs-text and silently drops
/// the value. Returns `(encoded_value, was_encoded)`; callers must set an encoding
/// indicator header when `was_encoded` is `true`.
pub fn encode_filename_for_header(name: &str) -> (String, bool) {
    let is_header_readable = HeaderValue::from_str(name)
        .map(|v| v.to_str().is_ok())
        .unwrap_or(false);

    if is_header_readable {
        (name.to_string(), false)
    } else {
        (urlencoding::encode(name).into_owned(), true)
    }
}

/// Check whether `path` falls under `mount_path` on a path-segment boundary:
/// `/static` matches `/static` and `/static/...`, but not `/staticfoo/...`.
///
/// Trailing slashes on `mount_path` are ignored (`"/static/"` equals `"/static"`).
/// An empty string `""` is treated as root mount `"/"`; callers that treat empty
/// as disabled (`webdav`, `zip_mount`) must check for empty before calling.
pub fn path_matches_mount(path: &str, mount_path: &str) -> bool {
    let mount = mount_path.trim_end_matches('/');
    if mount.is_empty() {
        return true;
    }
    // `starts_with` guarantees the slice offset below lands on a UTF-8 boundary.
    if !path.starts_with(mount) {
        return false;
    }
    let rest = &path[mount.len()..];
    rest.is_empty() || rest.starts_with('/')
}

/// Convert a request path into a percent-decoded path relative to `mount_path`.
///
/// Uses the same trailing-slash normalization as [`path_matches_mount`] and decodes
/// after stripping the mount prefix so encoded slashes do not alter mount matching.
/// Callers remain responsible for path-traversal checks (e.g. `canonicalize`) since
/// decoding can introduce `..`.
pub fn resolve_relative(mount_path: &str, path: &str) -> String {
    let mount = mount_path.trim_end_matches('/');
    let relative = if mount.is_empty() {
        path
    } else {
        path.strip_prefix(mount).unwrap_or("/")
    };

    // Fall back to raw relative path if percent-decoding yields invalid UTF-8.
    let decoded = urlencoding::decode(relative)
        .map(|c| c.into_owned())
        .unwrap_or_else(|_| relative.to_string());

    decoded.trim_start_matches('/').to_string()
}

/// Parse custom response headers (`"headers": {"Key": "Value"}`) from a mount config.
pub fn parse_custom_headers(config: &Value) -> HashMap<String, String> {
    let mut map = HashMap::new();
    if let Some(obj) = config.get("headers").and_then(|v| v.as_object()) {
        for (k, v) in obj {
            if let Some(s) = v.as_str() {
                map.insert(k.clone(), s.to_string());
            } else {
                crate::log_warn!("Ignoring non-string custom header: {}", k);
            }
        }
    }
    map
}

/// Inject custom headers onto a response (overwriting existing values; invalid names/values ignored).
pub fn inject_custom_headers(resp: &mut Response<Body>, headers: &HashMap<String, String>) {
    if headers.is_empty() {
        return;
    }
    for (k, v) in headers {
        match (k.parse::<hyper::header::HeaderName>(), HeaderValue::from_str(v)) {
            (Ok(name), Ok(value)) => {
                resp.headers_mut().insert(name, value);
            }
            _ => crate::log_warn!("Ignoring invalid custom header: {}: {}", k, v),
        }
    }
}

/// Result of parsing a single HTTP `Range: bytes=...` header against a known resource size.
#[derive(Debug, PartialEq, Eq)]
pub enum ByteRange {
    /// No applicable single byte-range (missing, non-bytes unit, malformed, or multi-range).
    /// Callers should respond with `200 OK` and the full representation.
    None,
    /// Inclusive byte range `[start, end]` where `start <= end < total_len`.
    Satisfiable { start: u64, end: u64 },
    /// Syntactically valid single byte-range that cannot be satisfied for `total_len`.
    /// Callers should respond with `416 Range Not Satisfiable` and `Content-Range: bytes */<total_len>`.
    Unsatisfiable,
}

/// Parse an HTTP `Range` header for a single `bytes=` range.
pub fn parse_byte_range(range_header: Option<&str>, total_len: u64) -> ByteRange {
    let Some(raw) = range_header else {
        return ByteRange::None;
    };
    let trimmed = raw.trim();
    let Some(spec) = trimmed.strip_prefix("bytes=") else {
        return ByteRange::None;
    };
    let spec = spec.trim();
    // Multi-range requests are not supported; ignore and return full 200 OK.
    if spec.contains(',') {
        return ByteRange::None;
    }
    let Some((start_str, end_str)) = spec.split_once('-') else {
        return ByteRange::None;
    };
    let start_str = start_str.trim();
    let end_str = end_str.trim();

    if start_str.is_empty() && end_str.is_empty() {
        return ByteRange::None;
    }

    if total_len == 0 {
        return ByteRange::Unsatisfiable;
    }

    if start_str.is_empty() {
        // Suffix byte-range-spec: `bytes=-N`
        let Ok(suffix) = end_str.parse::<u64>() else {
            return ByteRange::None;
        };
        if suffix == 0 {
            return ByteRange::Unsatisfiable;
        }
        let start = total_len.saturating_sub(suffix);
        return ByteRange::Satisfiable {
            start,
            end: total_len - 1,
        };
    }

    let Ok(start) = start_str.parse::<u64>() else {
        return ByteRange::None;
    };

    if start >= total_len {
        return ByteRange::Unsatisfiable;
    }

    if end_str.is_empty() {
        // Open-ended range: `bytes=start-`
        ByteRange::Satisfiable {
            start,
            end: total_len - 1,
        }
    } else {
        let Ok(end) = end_str.parse::<u64>() else {
            return ByteRange::None;
        };
        if end < start {
            return ByteRange::None;
        }
        ByteRange::Satisfiable {
            start,
            end: end.min(total_len - 1),
        }
    }
}
