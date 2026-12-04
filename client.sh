#!/bin/sh
# EPL421 - Άσκηση 4. Ομαδική εργασία: Γιώργος Φωτίου, Γιώργος Μαυρονικόλας
# Solves every puzzle file in DIR through the running server (./run.sh) and writes
# each solution, under the same file name, to solutions/ (or -o OUTDIR).
#
#   ./client.sh [-h host] [-p port] [-c conns] [-k cafile] [-o outdir] DIR
#
# Defaults: localhost, port 4433, 40 connections (the server's PROCESSES), the
# certificate run.sh created in certs/.
HERE=$(cd "$(dirname "$0")" && pwd) || exit 1
make -s -C "$HERE" client || { echo "client.sh: build failed" >&2; exit 1; }
exec "$HERE/build/client" -k "$HERE/certs/cert.pem" "$@"
