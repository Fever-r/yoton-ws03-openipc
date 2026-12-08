#!/bin/sh
# /cgi-bin/ws03/licenses.cgi   READ ONLY (GET): third-party notices and licences.
#
# GPLv3 section 5(d) asks an interactive interface to show "Appropriate Legal
# Notices"; this is that page, and MIT asks its notice to travel with the copy.
# It prints /usr/share/licenses/THIRD_PARTY_NOTICES.md, which is part of the
# read-only squashfs.
#
# Nothing from the request is used: no QUERY_STRING, no parameter, no filename
# from the client. The path below is a literal, so there is nothing to traverse
# with, and no argument reaches cat. Anything but a GET lands on the same
# static answer, which is harmless for a read.
. ${WS03_LIB:-/usr/lib/ws03}/cgi.sh

NOTICES=/usr/share/licenses/THIRD_PARTY_NOTICES.md

printf 'Content-Type: text/plain; charset=utf-8\r\n'
printf 'Cache-Control: no-cache\r\n'
printf '\r\n'

if [ -s "$NOTICES" ]; then
	cat "$NOTICES"
else
	printf 'No licence notices on this image: %s is missing.\n' "$NOTICES"
fi
