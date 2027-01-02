import http.server, threading, subprocess, sys
class Origin(http.server.BaseHTTPRequestHandler):
    protocol_version='HTTP/1.1'
    def log_message(self,*_): pass
    def do_GET(self):
        p=self.path
        if p=='/fixed': self.send_response(200);self.send_header('Content-Length','3');self.end_headers();self.wfile.write(b'A\0B')
        elif p=='/chunked': self.send_response(200);self.send_header('Transfer-Encoding','chunked');self.end_headers();self.wfile.write(b'2\r\nab\r\n3\r\ncde\r\n0\r\nX-Test: ok\r\n\r\n')
        elif p=='/bad': self.send_response(200);self.send_header('Content-Length','3');self.send_header('Transfer-Encoding','chunked');self.end_headers();self.close_connection=True
        elif p=='/truncated': self.send_response(200);self.send_header('Content-Length','5');self.end_headers();self.wfile.write(b'ab');self.close_connection=True
        elif p=='/close': self.send_response(200);self.send_header('Connection','close');self.end_headers();self.wfile.write(b'close');self.close_connection=True
        elif p=='/huge': self.send_response(200);self.send_header('Content-Length','99999999');self.end_headers();self.close_connection=True
        self.wfile.flush()
server=http.server.ThreadingHTTPServer(('127.0.0.1',0),Origin)
thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
try: subprocess.run([sys.argv[1],str(server.server_port)],check=True,timeout=20);print('NATIVE_OUTBOUND_POOL_FRAMING_PASS')
finally: server.shutdown();server.server_close();thread.join()
