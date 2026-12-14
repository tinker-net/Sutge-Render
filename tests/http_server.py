from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import subprocess, sys, threading, time

class Handler(BaseHTTPRequestHandler):
    attempts = 0
    def do_GET(self):
        if self.path == '/finite':
            self.send_response(200)
            self.send_header('Content-Length', '6')
            self.end_headers()
            self.wfile.write(b'abcdef')
        elif self.path == '/live':
            Handler.attempts += 1
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'abc' if Handler.attempts == 1 else b'def')
            self.wfile.flush()
            if Handler.attempts == 1:
                time.sleep(3)
        else:
            self.send_error(404)

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
try:
    subprocess.run([sys.argv[1], f'http://127.0.0.1:{server.server_port}'], check=True, timeout=20)
finally:
    server.shutdown()
