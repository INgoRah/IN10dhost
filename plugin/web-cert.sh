#!/bin/sh
# Certificates for HTTPS of the web plugin in the LAN, no domain needed.
#
#   web-cert.sh [name-or-ip ...]
#
# Makes a small CA of its own once (ca.crt, ca.key) and with it a
# certificate for this board (web.crt, web.key). Without arguments for
# the host name, <host>.local and every IPv4 address of the board.
#
# The CA is limited to exactly these names and addresses (name
# constraints): installed on a phone it cannot vouch for any other
# site, even if ca.key gets out. To add a name later, remove ca.* and
# run it again, then install the new ca.crt on the phones.
#
# Install ca.crt (not ca.key!) on every phone and browser. The web
# plugin can hand it out over plain HTTP (http_port, see below): open
# http://<board>:8080/ on the phone and follow the page. Compare the
# fingerprint it shows with the one printed here before installing -
# a plain download can be swapped on its way.
#   Android: Settings > Security > Encryption & credentials >
#            Install a certificate > CA certificate
#   iOS:     open it (mail, AirDrop), Settings > Profile Downloaded >
#            Install, then Settings > General > About >
#            Certificate Trust Settings > enable full trust
#
# And in in10d.json:
#   "web": { "port": 8443, "cert": "/etc/in10d/web/web.crt",
#            "key": "/etc/in10d/web/web.key",
#            "http_port": 8080, "ca": "/etc/in10d/web/ca.crt" }
#
# Run it again before web.crt runs out (DAYS): the CA stays, the phones
# need nothing new. A touch of /mnt/1wire/settings/plugins/web makes
# the plugin take the new one.
set -eu

DIR=${DIR:-/etc/in10d/web}
DAYS=${DAYS:-825}
CA_DAYS=${CA_DAYS:-3650}

if [ $# -eq 0 ]; then
	host=$(hostname)
	set -- "$host" "$host.local" $(hostname -I 2>/dev/null || true)
fi

san=""
nc=""
for n in "$@"; do
	case $n in
	*:*)	continue ;;	# IPv6: the LAN has IPv4 anyway
	*[!0-9.]*)
		san="$san,DNS:$n"
		nc="$nc,permitted;DNS:$n" ;;
	*)
		san="$san,IP:$n"
		nc="$nc,permitted;IP:$n/255.255.255.255" ;;
	esac
done
san=${san#,}
nc=${nc#,}
[ -n "$san" ] || { echo "no name or address" >&2; exit 1; }

mkdir -p "$DIR"
cd "$DIR"
umask 077

if [ ! -f ca.key ]; then
	openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
		-keyout ca.key -out ca.crt -days "$CA_DAYS" \
		-subj "/CN=in10d local CA $(hostname)" \
		-addext "basicConstraints=critical,CA:TRUE,pathlen:0" \
		-addext "keyUsage=critical,keyCertSign,cRLSign" \
		-addext "nameConstraints=critical,$nc"
	chmod 644 ca.crt
	echo "new CA: install $DIR/ca.crt on the phones"
fi

cat > web.ext <<EOF
basicConstraints=critical,CA:FALSE
keyUsage=critical,digitalSignature
extendedKeyUsage=serverAuth
subjectAltName=$san
EOF
openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
	-keyout web.key -out web.csr -subj "/CN=$1"
openssl x509 -req -in web.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
	-out web.crt -days "$DAYS" -extfile web.ext
rm -f web.csr web.ext
chmod 644 web.crt

echo "web.crt for $san, valid $DAYS days"
echo "ca.crt $(openssl x509 -in ca.crt -noout -fingerprint -sha256)"
