# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "Edge HTTPS Probe"
# description = "Fetches https://www.google.com/generate_204 from a worker thread and shows the result in its window (plugin runtime hand test)."
# author = "EdgeSlicer test"
# version = "1.0"
# type = "script"
# ///
"""Hand-test fixture for the hosted plugin runtime (no dependencies, stdlib only).

Run "HTTPS probe" from its card. The window's Fetch button starts a worker thread that does an
HTTPS GET with urllib and posts the result (status, bytes, or the error with its type) back to
the page, the way 3D Model Search posts its results. The first fetch asks for network access;
after Allow, close the window and run the probe again (the helper restarts with network).
"""
import ssl
import sys
import threading
import time
import urllib.request

import orca

URL = "https://www.google.com/generate_204"

PAGE = """<!doctype html><html><body style="font-family:sans-serif">
<h3>HTTPS probe</h3>
<p>URL: <code>""" + URL + """</code></p>
<button id="go">Fetch</button>
<pre id="out">idle</pre>
<script>
document.getElementById("go").onclick = () => {
  document.getElementById("out").textContent = "fetching...";
  window.orca.postMessage({action: "fetch"});
};
window.orca.onMessage((msg) => {
  if (msg && msg.action === "result") document.getElementById("out").textContent = msg.text;
});
</script></body></html>"""


def fetch():
    start = time.monotonic()
    try:
        req = urllib.request.Request(URL, headers={"User-Agent": "EdgeSlicer-https-probe"})
        with urllib.request.urlopen(req, timeout=20, context=ssl.create_default_context()) as r:
            body = r.read()
            return "OK status=%d bytes=%d in %.1fs" % (r.status, len(body), time.monotonic() - start)
    except Exception as e:  # shown on the page and in the helper log
        print("[https_probe] fetch failed: %s: %s" % (type(e).__name__, e), file=sys.stderr, flush=True)
        return "FAILED %s: %s" % (type(e).__name__, e)


class Probe(orca.script.ScriptPluginCapabilityBase):
    def __init__(self):
        super().__init__()
        self.win = None

    def get_name(self):
        return "HTTPS probe"

    def execute(self):
        def on_message(msg):
            if (msg or {}).get("action") == "fetch":
                def work():
                    text = fetch()
                    if self.win is not None and self.win.is_open():
                        self.win.post({"action": "result", "text": text})
                threading.Thread(target=work, daemon=True).start()

        self.win = orca.host.ui.create_window(html=PAGE, title="HTTPS probe", width=520, height=320,
                                              on_message=on_message)
        return orca.ExecutionResult.success("window opened")


@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
