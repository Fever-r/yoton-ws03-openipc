#!/bin/sh
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh
json_hdr
param hw
if [ "$P" = 1 ]; then exec /usr/bin/ws03ctl status --hw; fi
exec /usr/bin/ws03ctl status
