"""TLS-pinned HTTPS transport for DAISY iOS Steam startup/verification requests."""
import argparse
import hmac
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
from pathlib import Path
import plistlib
import re
import secrets
import ssl
import subprocess
import tempfile

DEFAULT_PORT = 18428


def wifi_address():
    for iface in ("en0", "en1"):
        r = subprocess.run(["/sbin/ifconfig", iface, "inet"], capture_output=True, text=True)
        m = re.search(r"^\s*inet ([0-9.]+)\s", r.stdout, flags=re.MULTILINE)
        if not r.returncode and m:
            return m[1]
    return None


def prepare_pairing(out_dir, port=DEFAULT_PORT):
    out_dir = Path(out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    pairing = out_dir / "WiFiPairing.plist"
    cert_path = out_dir / "WiFiServer.pem"
    key_path = out_dir / "WiFiServer.key"
    if all(p.is_file() for p in (pairing, cert_path, key_path)):
        print(f"Using existing Wi-Fi pairing in {out_dir}")
        return pairing

    host = subprocess.check_output(["/usr/sbin/scutil", "--get", "LocalHostName"], text=True).strip() + ".local"
    if not re.fullmatch(r"[a-zA-Z0-9-]+\.local", host):
        raise RuntimeError("Unable to determine this Mac's Bonjour name.")
    ip = wifi_address()
    names = f"DNS:{host}" + (f",IP:{ip}" if ip else "")
    with tempfile.TemporaryDirectory(dir=out_dir) as tmp:
        tmp = Path(tmp)
        cert, key = tmp / "server.pem", tmp / "server.key"
        openssl = "/usr/bin/openssl"
        subprocess.run([
            openssl, "req", "-new", "-x509", "-nodes", "-newkey", "rsa:2048",
            "-sha256", "-days", "365", "-subj", f"/CN={host}",
            "-addext", f"subjectAltName={names}",
            "-addext", "extendedKeyUsage=serverAuth",
            "-out", cert, "-keyout", key,
        ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        der = subprocess.check_output([openssl, "x509", "-in", cert, "-outform", "der"])
        prof = tmp / "pairing.plist"
        prof.write_bytes(plistlib.dumps({
            "Host": host, "Address": ip or "", "Port": port,
            "Certificate": der, "Token": secrets.token_hex(32),
        }))
        key.chmod(0o600)
        prof.chmod(0o600)
        cert.replace(cert_path)
        key.replace(key_path)
        prof.replace(pairing)
    print(f"Prepared Wi-Fi pairing for {host} ({ip or 'bonjour-only'}) in {out_dir}.")
    return pairing


class _SteamHandler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        srv = self.server
        auth = self.headers.get("Authorization", "").encode("utf-8")
        if self.path != "/steam" or not hmac.compare_digest(auth, srv.authorization):
            self.send_error(403)
            return
        try:
            size = int(self.headers.get("Content-Length", "0"))
            doc = json.loads(self.rfile.read(size)) if 0 < size <= 4096 else None
        except (ValueError, OSError):
            doc = None
        if not srv.validate(doc):
            self.send_error(400)
            return
        if doc["op"] == "restart" and srv.session != doc["session"]:
            srv.steam.close()
            srv.session = doc["session"]
            srv.reply = None
        if srv.session != doc["session"]:
            self.send_error(409)
            return
        reply = srv.reply
        if not reply or reply["request"] != doc["request"] or reply["op"] != doc["op"]:
            op = doc["op"]
            try:
                if op == "finished":
                    srv.steam.close()
                    body = {}
                else:
                    body = srv.steam.dispatch(op)
                    body["warnings"] = srv.steam.drain_warnings()
                print(f"Steam {op} completed over Wi-Fi.", flush=True)
            except (OSError, RuntimeError) as err:
                print(f"Steam {op} failed: {err}", flush=True)
                body = {"error": str(err)}
            reply = srv.reply = dict(body, session=doc["session"], request=doc["request"], op=op)
        data = json.dumps(reply).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


class _SteamWiFiServer(HTTPServer):
    def __init__(self, address, context, authorization, steam, validate):
        self.context, self.authorization = context, authorization
        self.steam, self.validate = steam, validate
        self.session = self.reply = None
        super().__init__(address, _SteamHandler)

    def get_request(self):
        conn, addr = super().get_request()
        try:
            conn.settimeout(4)
            return self.context.wrap_socket(conn, server_side=True), addr
        except OSError:
            conn.close()
            raise


def serve_wifi(out_dir, steam, validate):
    out_dir = Path(out_dir).resolve()
    pairing = out_dir / "WiFiPairing.plist"
    cert = out_dir / "WiFiServer.pem"
    key = out_dir / "WiFiServer.key"
    if not pairing.is_file():
        raise RuntimeError(f"Missing {pairing}. Run with --prepare-wifi first and rebuild the iPad app.")
    profile = plistlib.loads(pairing.read_bytes())
    ip = wifi_address()
    if not ip:
        raise RuntimeError("No active Wi-Fi IPv4 address found on this Mac.")
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(cert, key)
    auth = ("Bearer " + profile["Token"]).encode("ascii")
    with _SteamWiFiServer((ip, profile["Port"]), ctx, auth, steam, validate) as srv:
        print(f"Waiting on {profile['Host']} ({ip}:{profile['Port']}). Launch the game on your iPad.", flush=True)
        srv.serve_forever()


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--out-dir", type=Path, required=True)
    p.add_argument("--port", type=int, default=DEFAULT_PORT)
    args = p.parse_args()
    prepare_pairing(args.out_dir, args.port)
