#!/bin/sh
# LocalDesk: creates a local CA and a server cert for this machine's mDNS name (<hostname>.local)
# in ~/.config/localdesk (or $XDG_CONFIG_HOME/localdesk), where the server looks for them.
# Install ca.crt from there on each client device (iPhone: open it in Safari, install the
# profile, then Settings > General > About > Certificate Trust Settings).
# Never share or commit ca.key: whoever holds it can make certs that devices trusting the CA
# accept (only for the name below: the CA is name-constrained).
# Usage: scripts/make-cert.sh [name] [extra-ip...]   (name defaults to $(hostname).local)
set -e
NAME=${1:-$(hostname).local}
[ $# -gt 0 ] && shift
DIR=${XDG_CONFIG_HOME:-$HOME/.config}/localdesk
umask 077
mkdir -p "$DIR" && cd "$DIR"
if [ -e ca.key ]; then
  echo "$DIR already has a CA. Delete $DIR to start over (every device then has to" >&2
  echo "trust the new ca.crt)." >&2
  exit 1
fi

SAN="DNS:$NAME"
for ip in "$@"; do SAN="$SAN,IP:$ip"; done

# CA (install this one on the iPhone). Name-constrained to the server name, so even if
# ca.key leaks it can't sign certs for other sites.
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out ca.key
openssl req -x509 -new -key ca.key -sha256 -days 3650 -out ca.crt \
  -subj "/O=LocalDesk/CN=LocalDesk CA ($NAME)" \
  -addext "basicConstraints=critical,CA:TRUE,pathlen:0" \
  -addext "keyUsage=critical,keyCertSign,cRLSign" \
  -addext "nameConstraints=critical,permitted;DNS:$NAME$(for ip in "$@"; do printf ',permitted;IP:%s/255.255.255.255' "$ip"; done)"

# Server cert, signed by the CA
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out server.key
openssl req -new -key server.key -out server.csr -subj "/CN=$NAME"
cat >server.ext <<EXT
basicConstraints=CA:FALSE
keyUsage=critical,digitalSignature
extendedKeyUsage=serverAuth
subjectAltName=$SAN
EXT
openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
  -out server.crt -days 825 -sha256 -extfile server.ext
rm -f server.csr server.ext ca.srl

openssl verify -CAfile ca.crt server.crt
openssl x509 -in server.crt -noout -ext subjectAltName
echo "Written to $DIR. Install $DIR/ca.crt on your devices."
