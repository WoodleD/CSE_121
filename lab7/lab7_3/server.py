import json
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, HTTPServer

_cache = {"text": None, "time": 0}

def get_location():
    # Cache for 10 minutes so we don't hammer the API
    if _cache["text"] is None or time.time() - _cache["time"] > 600:
        url = "http://ip-api.com/json/?fields=status,city,regionName,country,lat,lon"
        with urllib.request.urlopen(url, timeout=5) as r:
            d = json.load(r)
        if d.get("status") != "success":
            raise RuntimeError("lookup failed")
        _cache["text"] = f"{d['city']}, {d['regionName']}, {d['country']} ({d['lat']}, {d['lon']})"
        _cache["time"] = time.time()
    return _cache["text"]

class Handler(BaseHTTPRequestHandler):
    def _reply(self, code, text):
        body = text.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/location":
            try:
                self._reply(200, get_location())
            except Exception as e:
                self._reply(502, f"location lookup failed: {e}")
        else:
            self._reply(404, "not found")

    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        print("Received:", self.rfile.read(n).decode())
        self._reply(200, "ok")

HTTPServer(("0.0.0.0", 1234), Handler).serve_forever()