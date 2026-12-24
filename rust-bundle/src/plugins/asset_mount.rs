use super::{parse_byte_range, ByteRange, Plugin, PluginAction};
use async_trait::async_trait;
use hyper::{header, Body, Method, Request, Response, StatusCode};
use serde_json::Value;
use std::any::Any;
use std::collections::HashMap;
use std::path::Path;
use std::sync::{Arc, Mutex};

use crate::utils::get_content_type;

#[derive(Debug, Clone)]
struct AssetMountConfig {
    mount_path: String,
    prefix: String,
    default_index: Vec<String>,
    show_hidden: bool,
    fallback_404: bool,
    custom_headers: HashMap<String, String>,
}

impl Default for AssetMountConfig {
    fn default() -> Self {
        Self {
            mount_path: "/".to_string(),
            prefix: String::new(),
            default_index: vec!["index.html".to_string(), "index.htm".to_string()],
            show_hidden: false,
            fallback_404: false,
            custom_headers: HashMap::new(),
        }
    }
}

fn not_found_response(custom_headers: &HashMap<String, String>) -> Response<Body> {
    let mut resp = Response::builder()
        .status(StatusCode::NOT_FOUND)
        .body(Body::from("404 Not Found"))
        .unwrap();
    super::inject_custom_headers(&mut resp, custom_headers);
    resp
}

/// Plugin that serves read-only static assets directly from Android APK `assets/`
/// via `AAssetManager`, supporting `GET`/`HEAD`, `default_index`, and HTTP byte ranges (206).
pub struct AssetMountPlugin {
    config: Arc<Mutex<AssetMountConfig>>,
}

impl AssetMountPlugin {
    pub fn new(mount_path: String, prefix: String) -> Self {
        let mut cfg = AssetMountConfig::default();
        cfg.mount_path = mount_path;
        cfg.prefix = normalize_prefix(&prefix);
        Self {
            config: Arc::new(Mutex::new(cfg)),
        }
    }
}

/// Trim leading/trailing slashes and backslashes from an asset prefix.
pub(crate) fn normalize_prefix(prefix: &str) -> String {
    prefix
        .trim()
        .replace('\\', "/")
        .trim_matches('/')
        .to_string()
}

/// Safely join an asset `prefix` with a percent-decoded `relative` request path.
///
/// Returns `None` if the relative path attempts traversal (`..`, `.`), contains
/// NUL bytes or backslashes, or accesses a hidden dot-segment when `show_hidden` is false.
pub(crate) fn resolve_asset_path(prefix: &str, relative: &str, show_hidden: bool) -> Option<String> {
    if relative.contains('\0') || relative.contains('\\') {
        return None;
    }

    let mut segments: Vec<&str> = Vec::new();
    for seg in relative.split('/') {
        if seg.is_empty() {
            continue;
        }
        if seg == "." || seg == ".." {
            return None;
        }
        if !show_hidden && seg.starts_with('.') {
            return None;
        }
        segments.push(seg);
    }

    let clean_prefix = normalize_prefix(prefix);
    if segments.is_empty() {
        return Some(clean_prefix);
    }

    let rel_joined = segments.join("/");
    if clean_prefix.is_empty() {
        Some(rel_joined)
    } else {
        Some(format!("{}/{}", clean_prefix, rel_joined))
    }
}

/// Build the ordered list of candidate asset paths to try for a request.
pub(crate) fn candidate_asset_paths(
    resolved: &str,
    request_is_dir_like: bool,
    default_index: &[String],
) -> Vec<String> {
    let mut candidates = Vec::new();
    let trimmed = resolved.trim_matches('/');

    if !request_is_dir_like && !trimmed.is_empty() {
        candidates.push(trimmed.to_string());
    }

    for idx in default_index {
        let idx_clean = idx.trim_matches('/');
        if idx_clean.is_empty() {
            continue;
        }
        if trimmed.is_empty() {
            candidates.push(idx_clean.to_string());
        } else {
            candidates.push(format!("{}/{}", trimmed, idx_clean));
        }
    }

    candidates
}

#[cfg(target_os = "android")]
mod android_asset {
    use super::super::{parse_byte_range, ByteRange};
    use std::ffi::{c_void, CString};
    use std::os::raw::{c_char, c_int};
    use std::sync::atomic::Ordering;

    const AASSET_MODE_RANDOM: c_int = 1;

    #[repr(C)]
    struct AAssetManager {
        _private: [u8; 0],
    }

    #[repr(C)]
    struct AAsset {
        _private: [u8; 0],
    }

    #[link(name = "android")]
    extern "C" {
        fn AAssetManager_open(
            mgr: *mut AAssetManager,
            filename: *const c_char,
            mode: c_int,
        ) -> *mut AAsset;
        fn AAsset_getLength64(asset: *mut AAsset) -> i64;
        fn AAsset_seek64(asset: *mut AAsset, offset: i64, whence: c_int) -> i64;
        fn AAsset_read(asset: *mut AAsset, buf: *mut c_void, count: usize) -> c_int;
        fn AAsset_close(asset: *mut AAsset);
    }

    const SEEK_SET: c_int = 0;

    struct AssetGuard(*mut AAsset);

    impl Drop for AssetGuard {
        fn drop(&mut self) {
            if !self.0.is_null() {
                unsafe { AAsset_close(self.0) };
            }
        }
    }

    pub enum AssetReadOutcome {
        NotFound,
        NoAssetManager,
        Ok {
            asset_path: String,
            total_len: u64,
            status: u16,
            range: Option<(u64, u64)>,
            data: Vec<u8>,
        },
        RangeNotSatisfiable {
            asset_path: String,
            total_len: u64,
        },
    }

    pub fn read_first_matching(
        candidates: Vec<String>,
        is_head: bool,
        range_header: Option<String>,
    ) -> AssetReadOutcome {
        let mgr_ptr = crate::global::ANDROID_ASSET_MANAGER.load(Ordering::Acquire);
        if mgr_ptr.is_null() {
            return AssetReadOutcome::NoAssetManager;
        }
        let mgr = mgr_ptr as *mut AAssetManager;

        for candidate in candidates {
            let Ok(c_path) = CString::new(candidate.as_str()) else {
                continue;
            };
            let asset_ptr = unsafe { AAssetManager_open(mgr, c_path.as_ptr(), AASSET_MODE_RANDOM) };
            if asset_ptr.is_null() {
                continue;
            }
            let _guard = AssetGuard(asset_ptr);
            let len_i64 = unsafe { AAsset_getLength64(asset_ptr) };
            if len_i64 < 0 {
                continue;
            }
            let total_len = len_i64 as u64;

            match parse_byte_range(range_header.as_deref(), total_len) {
                ByteRange::Unsatisfiable => {
                    return AssetReadOutcome::RangeNotSatisfiable {
                        asset_path: candidate,
                        total_len,
                    };
                }
                ByteRange::Satisfiable { start, end } => {
                    let slice_len = (end - start + 1) as usize;
                    let data = if is_head {
                        Vec::new()
                    } else {
                        read_range(asset_ptr, start, slice_len)
                    };
                    return AssetReadOutcome::Ok {
                        asset_path: candidate,
                        total_len,
                        status: 206,
                        range: Some((start, end)),
                        data,
                    };
                }
                ByteRange::None => {
                    let data = if is_head {
                        Vec::new()
                    } else {
                        read_range(asset_ptr, 0, total_len as usize)
                    };
                    return AssetReadOutcome::Ok {
                        asset_path: candidate,
                        total_len,
                        status: 200,
                        range: None,
                        data,
                    };
                }
            }
        }

        AssetReadOutcome::NotFound
    }

    fn read_range(asset: *mut AAsset, start: u64, count: usize) -> Vec<u8> {
        if count == 0 {
            return Vec::new();
        }
        if start > 0 {
            let sought = unsafe { AAsset_seek64(asset, start as i64, SEEK_SET) };
            if sought < 0 {
                return Vec::new();
            }
        }
        let mut buf = vec![0u8; count];
        let mut offset = 0usize;
        while offset < count {
            let n = unsafe {
                AAsset_read(
                    asset,
                    buf[offset..].as_mut_ptr() as *mut c_void,
                    count - offset,
                )
            };
            if n <= 0 {
                break;
            }
            offset += n as usize;
        }
        buf.truncate(offset);
        buf
    }
}

#[async_trait]
impl Plugin for AssetMountPlugin {
    fn name(&self) -> &str {
        "asset_mount"
    }

    fn on_load(&self, config: &Value) -> Result<(), anyhow::Error> {
        let mut cfg = self.config.lock().unwrap();

        if let Some(path) = config.get("path").and_then(|v| v.as_str()) {
            cfg.mount_path = path.to_string();
        }
        if let Some(prefix) = config.get("prefix").and_then(|v| v.as_str()) {
            cfg.prefix = normalize_prefix(prefix);
        }
        if let Some(index_files) = config.get("default_index").and_then(|v| v.as_array()) {
            cfg.default_index.clear();
            for file in index_files {
                if let Some(filename) = file.as_str() {
                    cfg.default_index.push(filename.to_string());
                }
            }
        }
        if let Some(show_hidden) = config.get("show_hidden").and_then(|v| v.as_bool()) {
            cfg.show_hidden = show_hidden;
        }
        if let Some(fallback_404) = config.get("fallback_404").and_then(|v| v.as_bool()) {
            cfg.fallback_404 = fallback_404;
        }

        cfg.custom_headers = super::parse_custom_headers(config);

        crate::log_info!(
            "Asset mount loaded: mount={}, prefix={}, fallback_404={}",
            cfg.mount_path,
            cfg.prefix,
            cfg.fallback_404
        );
        Ok(())
    }

    fn should_handle(&self, req: &Request<Body>) -> bool {
        if req.method() != Method::GET && req.method() != Method::HEAD {
            return false;
        }
        let cfg = self.config.lock().unwrap();
        super::path_matches_mount(req.uri().path(), &cfg.mount_path)
    }

    async fn handle_request(&self, req: Request<Body>) -> Result<PluginAction, anyhow::Error> {
        let cfg = self.config.lock().unwrap().clone();
        let uri_path = req.uri().path().to_string();
        let is_head = req.method() == Method::HEAD;
        let range_header = req
            .headers()
            .get(header::RANGE)
            .and_then(|v| v.to_str().ok())
            .map(String::from);

        let relative = super::resolve_relative(&cfg.mount_path, &uri_path);
        let Some(resolved) = resolve_asset_path(&cfg.prefix, &relative, cfg.show_hidden) else {
            let mut resp = Response::builder()
                .status(StatusCode::FORBIDDEN)
                .body(Body::from("403 Forbidden"))
                .unwrap();
            super::inject_custom_headers(&mut resp, &cfg.custom_headers);
            return Ok(PluginAction::Handled(resp));
        };

        let request_is_dir_like = relative.is_empty() || uri_path.ends_with('/');
        let candidates = candidate_asset_paths(&resolved, request_is_dir_like, &cfg.default_index);

        #[cfg(target_os = "android")]
        {
            let outcome = tokio::task::spawn_blocking(move || {
                android_asset::read_first_matching(candidates, is_head, range_header)
            })
            .await?;

            let mut resp = match outcome {
                android_asset::AssetReadOutcome::NoAssetManager => Response::builder()
                    .status(StatusCode::INTERNAL_SERVER_ERROR)
                    .body(Body::from("Android AssetManager is not initialized"))
                    .unwrap(),
                android_asset::AssetReadOutcome::NotFound => {
                    if cfg.fallback_404 {
                        return Ok(PluginAction::Handled(not_found_response(&cfg.custom_headers)));
                    }
                    return Ok(PluginAction::PassThrough(req));
                }
                android_asset::AssetReadOutcome::RangeNotSatisfiable {
                    asset_path,
                    total_len,
                } => Response::builder()
                    .status(StatusCode::RANGE_NOT_SATISFIABLE)
                    .header(header::CONTENT_TYPE, get_content_type(Path::new(&asset_path)))
                    .header(header::ACCEPT_RANGES, "bytes")
                    .header(header::CONTENT_RANGE, format!("bytes */{}", total_len))
                    .body(Body::empty())
                    .unwrap(),
                android_asset::AssetReadOutcome::Ok {
                    asset_path,
                    total_len,
                    status,
                    range,
                    data,
                } => {
                    let content_type = get_content_type(Path::new(&asset_path));
                    let mut builder = Response::builder()
                        .status(status)
                        .header(header::CONTENT_TYPE, content_type)
                        .header(header::ACCEPT_RANGES, "bytes");

                    if let Some((start, end)) = range {
                        builder = builder
                            .header(
                                header::CONTENT_RANGE,
                                format!("bytes {}-{}/{}", start, end, total_len),
                            )
                            .header(header::CONTENT_LENGTH, end - start + 1);
                    } else {
                        builder = builder.header(header::CONTENT_LENGTH, total_len);
                    }

                    builder.body(Body::from(data)).unwrap()
                }
            };

            super::inject_custom_headers(&mut resp, &cfg.custom_headers);
            Ok(PluginAction::Handled(resp))
        }

        #[cfg(target_os = "ios")]
        {
            if let Some(bundle_dir) = ios_bundle_resources_path() {
                if let Ok(canonical_root) = bundle_dir.canonicalize() {
                    for candidate in candidates {
                        let file_path = canonical_root.join(&candidate);
                        if let Ok(canonical_file) = file_path.canonicalize() {
                            if !canonical_file.starts_with(&canonical_root) {
                                let mut resp = Response::builder()
                                    .status(StatusCode::FORBIDDEN)
                                    .body(Body::from("403 Forbidden"))
                                    .unwrap();
                                super::inject_custom_headers(&mut resp, &cfg.custom_headers);
                                return Ok(PluginAction::Handled(resp));
                            }
                            if canonical_file.is_file() {
                                let mut resp = super::static_file::StaticFilePlugin::file_response(
                                    &canonical_file,
                                    is_head,
                                    range_header.as_deref(),
                                )
                                .await?;
                                super::inject_custom_headers(&mut resp, &cfg.custom_headers);
                                return Ok(PluginAction::Handled(resp));
                            }
                        }
                    }
                }
            }
            // Keep unused-import lints clean on iOS targets.
            let _ = (parse_byte_range, ByteRange::None, get_content_type);
            let _ = Path::new("");
            if cfg.fallback_404 {
                Ok(PluginAction::Handled(not_found_response(&cfg.custom_headers)))
            } else {
                Ok(PluginAction::PassThrough(req))
            }
        }

        #[cfg(not(any(target_os = "android", target_os = "ios")))]
        {
            let _ = (candidates, is_head, range_header);
            // Keep unused-import lints clean on non-mobile targets.
            let _ = (parse_byte_range, ByteRange::None, get_content_type);
            let _ = Path::new("");
            if cfg.fallback_404 {
                Ok(PluginAction::Handled(not_found_response(&cfg.custom_headers)))
            } else {
                Ok(PluginAction::PassThrough(req))
            }
        }
    }

    fn as_any(&self) -> &dyn Any {
        self
    }
}

/// Resolve the iOS / Mac Catalyst main bundle resources directory path using CoreFoundation.
#[cfg(target_os = "ios")]
fn ios_bundle_resources_path() -> Option<std::path::PathBuf> {
    use std::ffi::{c_void, CStr};
    use std::os::raw::{c_char, c_int};
    use std::path::PathBuf;

    const K_CF_URL_POSIX_PATH_STYLE: isize = 0;
    const K_CF_STRING_ENCODING_UTF8: u32 = 0x0800_0100;

    #[link(name = "CoreFoundation", kind = "framework")]
    extern "C" {
        fn CFBundleGetMainBundle() -> *mut c_void;
        fn CFBundleCopyResourcesDirectoryURL(bundle: *mut c_void) -> *mut c_void;
        fn CFURLCopyFileSystemPath(url: *mut c_void, path_style: isize) -> *mut c_void;
        fn CFStringGetMaximumSizeForEncoding(length: isize, encoding: u32) -> isize;
        fn CFStringGetLength(s: *mut c_void) -> isize;
        fn CFStringGetCString(
            s: *mut c_void,
            buffer: *mut c_char,
            buffer_size: isize,
            encoding: u32,
        ) -> c_int;
        fn CFRelease(cf: *mut c_void);
    }

    unsafe {
        let bundle = CFBundleGetMainBundle();
        if bundle.is_null() {
            return None;
        }
        let url = CFBundleCopyResourcesDirectoryURL(bundle);
        if url.is_null() {
            return None;
        }
        let cf_path = CFURLCopyFileSystemPath(url, K_CF_URL_POSIX_PATH_STYLE);
        CFRelease(url);
        if cf_path.is_null() {
            return None;
        }
        let max_len = CFStringGetMaximumSizeForEncoding(
            CFStringGetLength(cf_path),
            K_CF_STRING_ENCODING_UTF8,
        ) + 1;
        let mut buf = vec![0u8; max_len as usize];
        let ok = CFStringGetCString(
            cf_path,
            buf.as_mut_ptr() as *mut c_char,
            max_len,
            K_CF_STRING_ENCODING_UTF8,
        );
        CFRelease(cf_path);
        if ok == 0 {
            return None;
        }
        let cstr = CStr::from_ptr(buf.as_ptr() as *const c_char);
        cstr.to_str().ok().map(PathBuf::from)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_normalize_prefix() {
        assert_eq!(normalize_prefix("/Web.bundle/waggle/"), "Web.bundle/waggle");
        assert_eq!(normalize_prefix("Web.bundle\\waggle"), "Web.bundle/waggle");
        assert_eq!(normalize_prefix("///"), "");
    }

    #[test]
    fn test_resolve_asset_path_valid() {
        assert_eq!(
            resolve_asset_path("Web.bundle/waggle", "js/app.js", false),
            Some("Web.bundle/waggle/js/app.js".to_string())
        );
        assert_eq!(
            resolve_asset_path("Web.bundle/waggle", "", false),
            Some("Web.bundle/waggle".to_string())
        );
        assert_eq!(
            resolve_asset_path("", "index.html", false),
            Some("index.html".to_string())
        );
    }

    #[test]
    fn test_resolve_asset_path_blocks_traversal_and_hidden() {
        assert_eq!(resolve_asset_path("web", "../secret", false), None);
        assert_eq!(resolve_asset_path("web", "a/../b", false), None);
        assert_eq!(resolve_asset_path("web", "./index.html", false), None);
        assert_eq!(resolve_asset_path("web", "a\\b", false), None);
        assert_eq!(resolve_asset_path("web", "a\0b", false), None);
        assert_eq!(resolve_asset_path("web", ".env", false), None);
        assert_eq!(
            resolve_asset_path("web", ".env", true),
            Some("web/.env".to_string())
        );
    }

    #[test]
    fn test_candidate_asset_paths() {
        let index = vec!["index.html".to_string(), "index.htm".to_string()];
        assert_eq!(
            candidate_asset_paths("web", true, &index),
            vec!["web/index.html", "web/index.htm"]
        );
        assert_eq!(
            candidate_asset_paths("web/app.js", false, &index),
            vec!["web/app.js", "web/app.js/index.html", "web/app.js/index.htm"]
        );
    }

    #[test]
    fn test_parse_byte_range() {
        assert_eq!(parse_byte_range(None, 100), ByteRange::None);
        assert_eq!(
            parse_byte_range(Some("bytes=0-9"), 100),
            ByteRange::Satisfiable { start: 0, end: 9 }
        );
        assert_eq!(
            parse_byte_range(Some("bytes=50-"), 100),
            ByteRange::Satisfiable { start: 50, end: 99 }
        );
        assert_eq!(
            parse_byte_range(Some("bytes=50-999"), 100),
            ByteRange::Satisfiable { start: 50, end: 99 }
        );
        assert_eq!(
            parse_byte_range(Some("bytes=-20"), 100),
            ByteRange::Satisfiable { start: 80, end: 99 }
        );
        assert_eq!(
            parse_byte_range(Some("bytes=-200"), 100),
            ByteRange::Satisfiable { start: 0, end: 99 }
        );
        assert_eq!(
            parse_byte_range(Some("bytes=100-"), 100),
            ByteRange::Unsatisfiable
        );
        assert_eq!(
            parse_byte_range(Some("bytes=-0"), 100),
            ByteRange::Unsatisfiable
        );
        assert_eq!(
            parse_byte_range(Some("bytes=0-0"), 0),
            ByteRange::Unsatisfiable
        );
        // Multi-range and invalid syntax fall back to full 200 OK
        assert_eq!(parse_byte_range(Some("bytes=0-1, 2-3"), 100), ByteRange::None);
        assert_eq!(parse_byte_range(Some("items=0-1"), 100), ByteRange::None);
        assert_eq!(parse_byte_range(Some("bytes=10-5"), 100), ByteRange::None);
    }

    #[tokio::test]
    async fn test_asset_mount_plugin_returns_403_for_traversal_and_hidden() {
        let plugin = AssetMountPlugin::new("/asset".to_string(), "test_web".to_string());
        for uri in ["/asset/../secret", "/asset/%2e%2e/secret", "/asset/.env"] {
            let req = Request::builder().uri(uri).method("GET").body(Body::empty()).unwrap();
            assert!(plugin.should_handle(&req), "should handle {}", uri);
            match plugin.handle_request(req).await.unwrap() {
                PluginAction::Handled(resp) => {
                    assert_eq!(resp.status(), StatusCode::FORBIDDEN, "expected 403 for {}", uri);
                }
                PluginAction::PassThrough(_) => panic!("expected 403 Handled for {}", uri),
            }
        }
    }

    #[tokio::test]
    async fn test_asset_mount_plugin_fallback_404() {
        let plugin = AssetMountPlugin::new("/asset".to_string(), "test_web".to_string());
        let req = Request::builder().uri("/asset/missing.js").method("GET").body(Body::empty()).unwrap();
        match plugin.handle_request(req).await.unwrap() {
            PluginAction::PassThrough(_) => {}
            PluginAction::Handled(resp) => panic!("expected PassThrough by default, got {}", resp.status()),
        }

        plugin
            .on_load(&serde_json::json!({
                "path": "/asset",
                "prefix": "test_web",
                "fallback_404": true,
                "headers": { "X-Asset-Fallback": "1" }
            }))
            .unwrap();
        let req = Request::builder().uri("/asset/missing.js").method("GET").body(Body::empty()).unwrap();
        match plugin.handle_request(req).await.unwrap() {
            PluginAction::Handled(resp) => {
                assert_eq!(resp.status(), StatusCode::NOT_FOUND);
                assert_eq!(
                    resp.headers().get("X-Asset-Fallback").and_then(|v| v.to_str().ok()),
                    Some("1")
                );
            }
            PluginAction::PassThrough(_) => panic!("expected 404 Handled when fallback_404 is true"),
        }
    }
}
