// Helper side of the localhost relay (owner 2026-12-01, option 2). In edge-plugin-host, for a
// plugin the user allowed localhost for, common Python HTTP clients send requests aimed at this
// computer to EdgeSlicer (host_call "host.net.localhost_http") instead of a socket, which Windows
// AppContainer would refuse. Nothing here is trusted: EdgeSlicer checks every request again
// (PluginLocalhostRelay.cpp). Installed by the host itself (no sitecustomize, nothing on disk).
//
// Covered: http.client (and so urllib.request, xmlrpc.client), requests (HTTPAdapter.send), httpx
// (sync HTTPTransport). Not covered: urllib3 used directly, aiohttp / httpx async, websockets,
// raw sockets, and calls from threads the plugin started (they get a clear ConnectionRefusedError).

#include "PluginLocalhostRelay.hpp"

#include "PluginIpcProtocol.hpp"

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/embed.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <slic3r/plugin/PluginAuditManager.hpp>

#include <boost/beast/core/detail/base64.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace py = pybind11;

namespace Slic3r::plugin_ipc {
namespace {

std::string b64_encode(const std::string& bytes)
{
    namespace b64 = boost::beast::detail::base64;
    std::string out(b64::encoded_size(bytes.size()), '\0');
    out.resize(b64::encode(out.data(), bytes.data(), bytes.size()));
    return out;
}

std::string b64_decode(const std::string& text)
{
    namespace b64 = boost::beast::detail::base64;
    std::string out(b64::decoded_size(text.size()), '\0');
    const auto  r = b64::decode(out.data(), text.data(), text.size());
    out.resize(r.first);
    return out;
}

[[noreturn]] void raise_os_error(PyObject* type, const std::string& message)
{
    PyErr_SetString(type, message.c_str());
    throw py::error_already_set();
}

// EdgeSlicer's refusal text -> the Python exception a client library expects for it.
[[noreturn]] void raise_relay_error(const std::string& message)
{
    if (message.find("timed out") != std::string::npos)
        raise_os_error(PyExc_TimeoutError, "localhost relay: " + message);
    if (message.find("connection refused") != std::string::npos)
        raise_os_error(PyExc_ConnectionRefusedError, "localhost relay: " + message);
    if (message.find("not allowed") != std::string::npos || message.find("no network grant") != std::string::npos ||
        message.find("belongs to EdgeSlicer") != std::string::npos)
        raise_os_error(PyExc_PermissionError, "localhost relay: " + message);
    raise_os_error(PyExc_ConnectionError, "localhost relay: " + message);
}

using Headers = std::vector<std::pair<std::string, std::string>>;

const char* const k_idle_message = "localhost relay: EdgeSlicer relays requests to this computer only while it waits on the plugin "
                                   "(a run, an event, a page message), not from a background thread between those";

// Stages a large body, sends the request, returns EdgeSlicer's reply. No Python here (GIL released).
nlohmann::json exchange(nlohmann::json args, const std::string& data, bool has_body, int timeout_ms)
{
    if (has_body && data.size() > RelayLimits{}.inline_body_bytes) {
        // Large body: EdgeSlicer creates a file in the plugin's storage folder, we fill it.
        const nlohmann::json staged = call_host(k_method_localhost_stage, nlohmann::json::object());
        const std::string    path   = staged.value("path", std::string());
        if (path.empty())
            throw std::runtime_error("cannot stage the request body");
        boost::nowide::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out)
            throw std::runtime_error("cannot stage the request body");
        out.write(data.data(), std::streamsize(data.size()));
        out.close();
        if (!out)
            throw std::runtime_error("cannot stage the request body");
        args["body_file"] = staged.value("name", std::string());
    } else if (has_body) {
        args["body_b64"] = b64_encode(data);
    }
    return call_host(k_method_localhost_http, args, timeout_ms + 15000);
}

std::tuple<int, std::string, Headers, py::bytes> relay_request(const std::string& method,
                                                               const std::string& url,
                                                               const Headers&     headers,
                                                               py::object         body,
                                                               py::object         timeout,
                                                               bool               verify)
{
    if (!in_child_process())
        raise_os_error(PyExc_ConnectionRefusedError, "localhost relay: only available in the plugin helper");
    if (PluginAuditManager::instance().current_plugin().empty())
        raise_os_error(PyExc_ConnectionRefusedError, k_idle_message);

    std::string data;
    bool        has_body = false;
    if (!body.is_none()) {
        data     = body.cast<std::string>(); // bytes or bytearray
        has_body = true;
    }
    int timeout_ms = RelayLimits{}.default_timeout_ms;
    if (!timeout.is_none()) {
        const double seconds = timeout.cast<double>();
        timeout_ms           = int(std::clamp(seconds, 0.1, double(RelayLimits{}.max_timeout_ms) / 1000.) * 1000.);
    }

    nlohmann::json hs = nlohmann::json::array();
    for (const auto& h : headers)
        hs.push_back(nlohmann::json::array({h.first, h.second}));
    nlohmann::json args = {{"method", method}, {"url", url}, {"headers", std::move(hs)}, {"timeout_ms", timeout_ms}, {"verify", verify}};

    std::string    failure;
    bool           idle = false;
    nlohmann::json reply;
    {
        // EdgeSlicer reads the host channel only while it waits on this helper (a run, an event, a
        // page message). A plugin thread between those would cross the main loop's reads, so it
        // is refused; the check and the calls hold the channel lock together.
        py::gil_scoped_release no_gil;
        bool                   active = false;
        auto                   lock   = lock_child_request(active);
        if (!active)
            idle = true;
        else
            try {
                reply = exchange(args, data, has_body, timeout_ms);
            } catch (const std::exception& ex) {
                failure = ex.what();
                if (failure.empty())
                    failure = "relay failed";
            }
    }
    if (idle)
        raise_os_error(PyExc_ConnectionRefusedError, k_idle_message);
    if (!failure.empty())
        raise_relay_error(failure);
    try {
        std::string response;
        if (reply.contains("body_file") && reply["body_file"].is_string()) {
            const std::string       path = reply["body_file"].get<std::string>();
            boost::nowide::ifstream in(path, std::ios::binary);
            if (!in)
                raise_os_error(PyExc_ConnectionError, "localhost relay: the staged response is missing");
            response.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            in.close();
            boost::system::error_code ec;
            boost::filesystem::remove(boost::filesystem::path(path), ec);
        } else {
            response = b64_decode(reply.value("body_b64", std::string()));
        }
        Headers out_headers;
        if (reply.contains("headers") && reply["headers"].is_array())
            for (const auto& pair : reply["headers"])
                if (pair.is_array() && pair.size() == 2 && pair[0].is_string() && pair[1].is_string())
                    out_headers.emplace_back(pair[0].get<std::string>(), pair[1].get<std::string>());
        return {reply.value("status", 0), reply.value("reason", std::string()), std::move(out_headers), py::bytes(response)};
    } catch (const py::error_already_set&) {
        throw;
    } catch (const std::exception& ex) {
        raise_relay_error(ex.what());
    }
}

// The shim. Runs once in the helper, before any plugin is imported, in its own module.
const char* k_shim_source = R"PYSHIM(
import sys, io, zlib, ssl, ipaddress, types, importlib.abc
import http.client as _hc
from urllib.parse import urlsplit as _urlsplit
import _edge_localhost as _relay

_HOSTS = set(_EDGE_RELAY_HOSTS)

def _norm_host(host):
    h = (host or "").strip().lower().rstrip(".")
    if h.startswith("[") and h.endswith("]"):
        h = h[1:-1]
    pct = h.find("%")
    if pct >= 0:
        h = h[:pct]
    return h

def is_relay_host(host):
    h = _norm_host(host)
    if h == "localhost" or h.endswith(".localhost"):
        return True
    try:
        ip = ipaddress.ip_address(h)
    except ValueError:
        return False
    return ip.is_loopback or str(ip) in _HOSTS

def _hostport(host, port, scheme):
    h = _norm_host(host)
    if ":" in h:
        h = "[" + h + "]"
    if port is None:
        port = 443 if scheme == "https" else 80
    return "%s:%d" % (h, port)

def _latin1(v):
    if isinstance(v, (bytes, bytearray)):
        return bytes(v).decode("latin-1")
    return str(v)

def relay(method, url, headers, body, timeout, verify):
    if body is not None:
        body = bytes(body)
    return _relay.request(method, url, [(_latin1(k), _latin1(v)) for k, v in headers], body, timeout, bool(verify))

class _Raw(io.BytesIO):
    pass

# ---- http.client (urllib.request, xmlrpc.client, plain http.client) -----------------------

def _dechunk(data):
    out = bytearray()
    pos = 0
    while True:
        eol = data.index(b"\r\n", pos)
        size = int(data[pos:eol].split(b";")[0].strip() or b"0", 16)
        pos = eol + 2
        if size == 0:
            return bytes(out)
        out += data[pos:pos + size]
        pos += size + 2

class _RelaySocket:
    """Stands in for the socket of an http.client connection to this computer."""
    def __init__(self, conn, scheme, verify):
        self._conn = conn
        self._scheme = scheme
        self._verify = verify
        self._out = bytearray()
    def sendall(self, data):
        self._out += data
    def send(self, data):
        self._out += data
        return len(data)
    def makefile(self, mode="rb", *args, **kwargs):
        raw = bytes(self._out)
        self._out = bytearray()
        return io.BytesIO(self._exchange(raw))
    def _exchange(self, raw):
        end = raw.find(b"\r\n\r\n")
        if end < 0:
            raise ConnectionError("localhost relay: incomplete request")
        head = raw[:end].decode("latin-1").split("\r\n")
        body = raw[end + 4:]
        method, target, _ = head[0].split(" ", 2)
        headers = []
        chunked = False
        for line in head[1:]:
            name, _, value = line.partition(":")
            value = value.strip()
            if name.strip().lower() == "transfer-encoding" and "chunked" in value.lower():
                chunked = True
            headers.append((name.strip(), value))
        if chunked:
            body = _dechunk(body)
        if not target.startswith("/"):
            target = "/" + target
        url = self._scheme + "://" + _hostport(self._conn.host, self._conn.port, self._scheme) + target
        timeout = self._conn.timeout if isinstance(self._conn.timeout, (int, float)) else None
        status, reason, rheaders, rbody = relay(method, url, headers, body if body or method in ("POST", "PUT", "PATCH") else None,
                                                timeout, self._verify)
        lines = ["HTTP/1.1 %d %s" % (status, reason or "")]
        for k, v in rheaders:
            lines.append("%s: %s" % (k, v))
        lines.append("Content-Length: %d" % (0 if method == "HEAD" else len(rbody)))
        return ("\r\n".join(lines) + "\r\n\r\n").encode("latin-1") + (b"" if method == "HEAD" else rbody)
    def settimeout(self, value):
        pass
    def setsockopt(self, *args):
        pass
    def shutdown(self, *args):
        pass
    def close(self):
        self._out = bytearray()

def _foreign(conn):
    # urllib3 / pip's vendored copies manage their own sockets; requests is patched one level up.
    module = type(conn).__module__ or ""
    return module.startswith("urllib3") or module.startswith("pip.")

_orig_connect = _hc.HTTPConnection.connect
def _connect(self):
    if not getattr(self, "_tunnel_host", None) and not _foreign(self) and is_relay_host(self.host):
        self.sock = _RelaySocket(self, "http", True)
        return
    return _orig_connect(self)
_hc.HTTPConnection.connect = _connect

_orig_https_connect = _hc.HTTPSConnection.connect
def _https_connect(self):
    if not getattr(self, "_tunnel_host", None) and not _foreign(self) and is_relay_host(self.host):
        ctx = getattr(self, "_context", None)
        verify = not (ctx is not None and ctx.verify_mode == ssl.CERT_NONE)
        self.sock = _RelaySocket(self, "https", verify)
        return
    return _orig_https_connect(self)
_hc.HTTPSConnection.connect = _https_connect

# ---- requests ------------------------------------------------------------------------------

def _merge_headers(pairs):
    merged = {}
    order = []
    for k, v in pairs:
        key = k.lower()
        if key in merged:
            merged[key] = (merged[key][0], merged[key][1] + ", " + v)
        else:
            merged[key] = (k, v)
            order.append(key)
    return [merged[k] for k in order]

def _decode_body(body, headers):
    enc = ""
    for k, v in headers:
        if k.lower() == "content-encoding":
            enc = v.strip().lower()
    try:
        if enc == "gzip":
            return zlib.decompress(body, 16 + zlib.MAX_WBITS), True
        if enc == "deflate":
            try:
                return zlib.decompress(body), True
            except zlib.error:
                return zlib.decompress(body, -zlib.MAX_WBITS), True
    except zlib.error:
        pass
    return body, False

def _patch_requests(adapters):
    import requests
    from requests.structures import CaseInsensitiveDict
    from requests.utils import get_encoding_from_headers
    from requests.cookies import extract_cookies_to_jar
    orig_send = adapters.HTTPAdapter.send
    if getattr(orig_send, "_edge_relay", False):
        return

    def send(self, request, stream=False, timeout=None, verify=True, cert=None, proxies=None):
        parts = _urlsplit(request.url)
        if parts.scheme not in ("http", "https") or not is_relay_host(parts.hostname or ""):
            return orig_send(self, request, stream=stream, timeout=timeout, verify=verify, cert=cert, proxies=proxies)
        body = request.body
        if body is None:
            data = None
        elif isinstance(body, str):
            data = body.encode("utf-8")
        elif isinstance(body, (bytes, bytearray)):
            data = bytes(body)
        elif hasattr(body, "read"):
            data = body.read()
            data = data.encode("utf-8") if isinstance(data, str) else data
        else:
            data = b"".join(c.encode("utf-8") if isinstance(c, str) else c for c in body)
        if isinstance(timeout, tuple):
            timeout = None if None in timeout else sum(timeout)
        headers = []
        for k, v in request.headers.items():
            if k.lower() == "accept-encoding":
                v = "gzip, deflate"  # what this shim can decode
            headers.append((k, v))
        try:
            status, reason, rheaders, rbody = relay(request.method, request.url, headers, data, timeout, verify is not False)
        except TimeoutError as e:
            raise requests.exceptions.ReadTimeout(str(e), request=request)
        except OSError as e:
            raise requests.exceptions.ConnectionError(str(e), request=request)
        content, decoded = _decode_body(rbody, rheaders)
        head = "".join("%s: %s\r\n" % (k, v) for k, v in rheaders) + "\r\n"
        msg = _hc.parse_headers(io.BytesIO(head.encode("latin-1")))
        raw = _Raw(rbody)
        raw._original_response = types.SimpleNamespace(msg=msg)
        raw.release_conn = lambda: None
        resp = requests.Response()
        resp.status_code = status
        resp.reason = reason
        resp.headers = CaseInsensitiveDict(_merge_headers(
            [(k, v) for k, v in rheaders if not (decoded and k.lower() == "content-encoding")]))
        resp.encoding = get_encoding_from_headers(resp.headers)
        resp.raw = raw
        resp._content = content
        resp._content_consumed = True
        resp.url = request.url
        resp.request = request
        resp.connection = self
        extract_cookies_to_jar(resp.cookies, request, raw)
        return resp
    send._edge_relay = True
    adapters.HTTPAdapter.send = send

# ---- httpx (sync) ---------------------------------------------------------------------------

def _patch_httpx(httpx):
    transport = getattr(httpx, "HTTPTransport", None)
    if transport is None or getattr(transport.handle_request, "_edge_relay", False):
        return
    orig = transport.handle_request

    def handle_request(self, request):
        url = request.url
        if url.scheme not in ("http", "https") or not is_relay_host(url.host):
            return orig(self, request)
        body = request.read()
        headers = [(k.decode("latin-1"), v.decode("latin-1")) for k, v in request.headers.raw]
        t = request.extensions.get("timeout", {}) or {}
        parts = [t.get("connect"), t.get("read")]
        timeout = None if None in parts else sum(parts)
        verify = True
        try:
            ctx = self._pool._ssl_context
            verify = ctx is None or ctx.verify_mode != ssl.CERT_NONE
        except Exception:
            pass
        try:
            status, reason, rheaders, rbody = relay(request.method, str(url), headers,
                                                    body if body else None, timeout, verify)
        except TimeoutError as e:
            raise httpx.ReadTimeout(str(e), request=request)
        except OSError as e:
            raise httpx.ConnectError(str(e), request=request)
        return httpx.Response(status_code=status,
                              headers=[(k.encode("latin-1"), v.encode("latin-1")) for k, v in rheaders],
                              content=rbody,
                              extensions={"reason_phrase": (reason or "").encode("latin-1"), "http_version": b"HTTP/1.1"},
                              request=request)
    handle_request._edge_relay = True
    transport.handle_request = handle_request

# ---- patch on import ------------------------------------------------------------------------

_PATCHERS = {"requests.adapters": _patch_requests, "httpx": _patch_httpx}

class _Loader(importlib.abc.Loader):
    def __init__(self, inner, patch):
        self._inner = inner
        self._patch = patch
    def __getattr__(self, name):
        return getattr(self._inner, name)
    def create_module(self, spec):
        return self._inner.create_module(spec)
    def exec_module(self, module):
        self._inner.exec_module(module)
        try:
            self._patch(module)
        except Exception as e:
            sys.stderr.write("edge localhost relay: could not patch %s: %r\n" % (module.__name__, e))

class _Finder(importlib.abc.MetaPathFinder):
    def find_spec(self, name, path, target=None):
        patch = _PATCHERS.get(name)
        if patch is None:
            return None
        for finder in sys.meta_path:
            if finder is self or not hasattr(finder, "find_spec"):
                continue
            spec = finder.find_spec(name, path, target)
            if spec is not None:
                if spec.loader is not None and hasattr(spec.loader, "exec_module"):
                    spec.loader = _Loader(spec.loader, patch)
                return spec
        return None

sys.meta_path.insert(0, _Finder())
for _name, _patch in _PATCHERS.items():
    if _name in sys.modules:
        _patch(sys.modules[_name])
)PYSHIM";

} // namespace

bool install_localhost_shim(const std::vector<std::string>& hosts, std::string& error)
{
    try {
        py::gil_scoped_acquire gil;
        py::module_            sys     = py::module_::import("sys");
        py::module_            types   = py::module_::import("types");
        py::object             shim    = types.attr("ModuleType")("_edge_localhost_shim");
        py::dict               globals = shim.attr("__dict__");
        globals["__builtins__"]        = py::module_::import("builtins");
        globals["_EDGE_RELAY_HOSTS"]   = py::cast(hosts);
        sys.attr("modules")["_edge_localhost_shim"] = shim;
        py::exec(k_shim_source, globals);
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

} // namespace Slic3r::plugin_ipc

PYBIND11_EMBEDDED_MODULE(_edge_localhost, m)
{
    m.doc() = "EdgeSlicer localhost relay (plugin helper only)";
    m.def("request", &Slic3r::plugin_ipc::relay_request, py::arg("method"), py::arg("url"), py::arg("headers"), py::arg("body"),
          py::arg("timeout"), py::arg("verify"));
}
