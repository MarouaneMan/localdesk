#!/bin/sh
# Creates a local CA and a server cert for this machine's LAN IP.
# Install certs/ca.crt on each client device (iPhone: Settings > General > About >
# Certificate Trust Settings). Usage: scripts/make-cert.sh 192.168.1.11
set -e
IP=${1:?usage: $0 <lan-ip>}
cd "$(dirname "$0")/.." && mkdir -p certs && cd certs

# CA (install this one on the iPhone)
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out ca.key
openssl req -x509 -new -key ca.key -sha256 -days 3650 -out ca.crt \
  -subj "/CN=Home Stream CA" \
  -addext "basicConstraints=critical,CA:TRUE" \
  -addext "keyUsage=critical,keyCertSign,cRLSign"

# Server cert, signed by the CA
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out server.key
openssl req -new -key server.key -out server.csr -subj "/CN=$IP"
cat >server.ext <<EXT
basicConstraints=CA:FALSE
keyUsage=critical,digitalSignature
extendedKeyUsage=serverAuth
subjectAltName=IP:$IP
EXT
openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
  -out server.crt -days 825 -sha256 -extfile server.ext

openssl verify -CAfile ca.crt server.crt
openssl x509 -in server.crt -noout -text | grep -A1 "Alternative Name"
