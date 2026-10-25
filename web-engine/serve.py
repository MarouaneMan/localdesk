import http.server, ssl
s = http.server.HTTPServer(('0.0.0.0', 8443), http.server.SimpleHTTPRequestHandler)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain('certs/server.crt', 'certs/server.key')
s.socket = ctx.wrap_socket(s.socket, server_side=True)
s.serve_forever()
