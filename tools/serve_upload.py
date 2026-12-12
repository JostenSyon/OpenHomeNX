#!/usr/bin/env python3
"""Serve dist/ e accetta upload: POST /upload -> log, POST /upload-save -> save.
Organizza in dist/uploads/logs/ e dist/uploads/saves/ (i vecchi file restano
in dist/uploads/ dov'erano, nessun move automatico)."""
import os, pathlib, datetime
import sys
import threading
import time
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

DIST = pathlib.Path(__file__).parent.parent / "dist"
LOG_DIR = DIST / "uploads" / "logs"
SAVE_DIR = DIST / "uploads" / "saves"
LOG_DIR.mkdir(parents=True, exist_ok=True)
SAVE_DIR.mkdir(parents=True, exist_ok=True)

MAX_LOG = 5 * 1024 * 1024
MAX_SAVE = 128 * 1024 * 1024

class Handler(SimpleHTTPRequestHandler):
    def __init__(self, *a, **kw):
        super().__init__(*a, directory=str(DIST), **kw)
    def end_headers(self):
        # Niente cache sul .nro/latest.json: la Switch deve sempre vedere
        # l'ultima build senza dover riavviare il server.
        self.send_header("Cache-Control", "no-store, no-cache, must-revalidate")
        self.send_header("Pragma", "no-cache")
        self.send_header("Expires", "0")
        super().end_headers()
    def copyfile(self, source, outputfile):
        # Chunk da 1MB invece dei 64KB di default: meno syscall/segmenti
        # TCP, meglio su WiFi verso Switch.
        import shutil
        shutil.copyfileobj(source, outputfile, length=1024 * 1024)
    def do_POST(self):
        from urllib.parse import urlsplit, parse_qs
        parts = urlsplit(self.path)
        if parts.path in ("/upload", "/upload.log"):
            return self._store(LOG_DIR, ".log", MAX_LOG, parts)
        if parts.path == "/upload-save":
            return self._store(SAVE_DIR, ".sav", MAX_SAVE, parts)
        self.send_error(404, "usa POST /upload o /upload-save")
    def _store(self, directory, ext, cap, parts):
        from urllib.parse import parse_qs
        # ?f=nome -> distingue più file dello stesso invio (es. libusbhsfs, Red)
        tag = "".join(parse_qs(parts.query).get("f", ["debug"]))[:24] or "debug"
        tag = "".join(c if (c.isalnum() or c in "-_") else "_" for c in tag)
        length = int(self.headers.get("Content-Length", 0) or 0)
        if length == 0 or length > cap:
            self.send_error(400, f"body vuoto o >{cap // (1024 * 1024)}MB")
            return
        data = self.rfile.read(length)
        ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S_%f")
        # prova a prendere IP client per nome file
        client = self.client_address[0].replace(".", "_")
        out = directory / f"{tag}_{ts}_{client}{ext}"
        try:
            out.write_bytes(data)
        except OSError as e:
            self.send_error(500, f"scrittura fallita: {e}")
            return
        print(f"[upload] {len(data)} byte -> {out}")
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.end_headers()
        self.wfile.write(b"ok")
    def log_message(self, fmt, *args):
        # log anche su stdout con timestamp
        print(f"{self.client_address[0]} - - [{self.log_date_time_string()}] {fmt%args}")

    def handle_error(self, request, client_address):
        # Client che si disconnette a meta download (Switch): niente traceback.
        import socket
        _, exc, _ = sys.exc_info()
        if isinstance(exc, (ConnectionResetError, BrokenPipeError, socket.timeout)):
            print(f"[{client_address[0]}] disconnesso")
            return
        super().handle_error(request, client_address)

if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv)>1 else 8000
    addr = ("0.0.0.0", port)
    print(f"Serving {DIST} su http://<ip>:{port}/  — POST /upload -> {LOG_DIR}/, /upload-save -> {SAVE_DIR}/")
    print(f"  update.cfg: url=http://<ip>:8000")
    # Watcher dist/: annuncia quando NRO/latest.json cambiano (niente restart,
    # i file sono letti da disco a ogni richiesta).
    def watch():
        seen = {}
        for name in ("OpenHomeNX.nro", "latest.json", "latest-r36s.json"):
            try:
                seen[name] = (DIST / name).stat().st_mtime
            except OSError:
                seen[name] = 0
        while True:
            time.sleep(2)
            for name in ("OpenHomeNX.nro", "latest.json", "latest-r36s.json"):
                try:
                    mt = (DIST / name).stat().st_mtime
                except OSError:
                    mt = 0
                if mt != seen[name]:
                    seen[name] = mt
                    ver, sha = "?", "?"
                    try:
                        import json
                        info = json.loads((DIST / "latest.json").read_text())
                        ver = info.get("version", "?")
                        sha = info.get("sha256", "?")[:12]
                    except OSError:
                        pass
                    print(f"[watch] {name} aggiornato -> v{ver} ({sha}) (gia servito, niente restart)")
    threading.Thread(target=watch, daemon=True).start()
    # Publish mDNS _ohnx-sync._tcp con role="update" (stesso servizio/schema
    # TXT di ohnx-hub/hub.py, solo il role cambia): permette di scegliere
    # questo server come update.cfg custom via scoperta invece che digitando
    # l'IP a mano — su R36S non c'e' tastiera virtuale, era l'unico modo
    # (vedi UI::editUpdateUrlSmart). Opzionale: se zeroconf manca l'HTTP
    # resta su comunque, mai bloccante.
    try:
        from zeroconf import ServiceInfo, Zeroconf
        import socket as _socket

        def _lan_ip():
            # Come hub.py: prova piu' target, mai loopback (un 127.x
            # pubblicato sarebbe irraggiungibile dalla Switch).
            for target in (("192.168.4.1", 80), ("192.168.1.1", 80), ("8.8.8.8", 80)):
                try:
                    s = _socket.socket(_socket.AF_INET, _socket.SOCK_DGRAM)
                    try:
                        s.connect(target)
                        ip = s.getsockname()[0]
                    finally:
                        s.close()
                    if ip and not ip.startswith("127."):
                        return ip
                except OSError:
                    continue
            return None

        lip = _lan_ip()
        hostname = _socket.gethostname().split(".")[0]
        # gethostname() su macOS e' gia' "Mac.fritz.box"/"Mac.local": il
        # server deve finire con UN solo ".local" (con ":8000" il doppio
        # suffisso ".local.local" non risolve per i client che seguono SRV).
        fqdn = _socket.gethostname()
        if fqdn.endswith("."):
            fqdn = fqdn[:-1]
        if fqdn.lower().endswith(".local"):
            fqdn = fqdn[:-len(".local")]
        svc = ServiceInfo(
            "_ohnx-sync._tcp.local.",
            "OHNX-Update-%s._ohnx-sync._tcp.local." % hostname,
            addresses=[_socket.inet_aton(lip)] if lip else None,
            port=port,
            properties={"v": "1", "api": "/", "role": "update", "dev": hostname},
            server=fqdn + ".local.",
        )
        zc = Zeroconf()
        zc.register_service(svc)
        print(f"[mdns] _ohnx-sync._tcp pubblicato (role=update, porta {port})")
    except ImportError:
        # Su macOS il python di Homebrew e' "externally managed" (pip install
        # rifiutata) e un upgrade di python fa sparire zeroconf: senza publish
        # il "cerca" dell'app non trova piu' questo server, in silenzio.
        # Se c'e' il venv dell'hub (zeroconf gia' pinnato) ci si ri-esegue
        # con quello; OHNX_SERVE_REEXEC evita il loop se manca anche li'.
        alt = pathlib.Path(__file__).parent.parent / "ohnx-hub" / ".venv" / "bin" / "python"
        if alt.exists() and os.environ.get("OHNX_SERVE_REEXEC") != "1":
            os.environ["OHNX_SERVE_REEXEC"] = "1"
            print(f"[mdns] zeroconf assente in {sys.executable}: riavvio con {alt}")
            # "-u": senza, il processo ri-eseguito bufferizza stdout su file e
            # i log del server (compreso il publish mDNS) restano invisibili.
            os.execv(str(alt), [str(alt), "-u", os.path.abspath(__file__)] + sys.argv[1:])
        print("[mdns] zeroconf assente, nessun publish (pip install zeroconf per abilitarlo)")
        zc = None
    except Exception as e:
        print(f"[mdns] publish fallito (non bloccante): {e}")
        zc = None
    try:
        ThreadingHTTPServer(addr, Handler).serve_forever()
    except KeyboardInterrupt:
        print("\nserver fermato.")
    finally:
        if zc is not None:
            try:
                zc.unregister_all_services()
                zc.close()
            except Exception:
                pass
