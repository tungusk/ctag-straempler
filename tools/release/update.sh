#!/bin/bash
# Update a running module to v0.10-beta5 over WiFi.
#
#   ./update.sh <ip-or-name>              the image is chosen from the chip
#   ./update.sh <ip-or-name> allchips     or say which: allchips | rev3
#   STRAMP_KEY=... ./update.sh <ip>       when the web lock is on
#
# "rev3" (every machine, Groove included) boots only on an ESP32 of revision 3 or
# newer; "allchips" boots on any ESP32 and has every machine except Groove. The
# module reports its chip on /sysinfo from this release on. Older firmware does not,
# so from there this script installs allchips, which is always safe: run it a second
# time afterwards and a revision 3 module moves on to the image with Groove.
# The module must not be recording, and Radio should be stopped.
set -e
IP="${1:?usage: ./update.sh <ip-or-name> [allchips|rev3]}"
WANT="${2:-}"
KEY=(-H "X-Key: ${STRAMP_KEY:-}")
cd "$(dirname "$0")"
STATE=$(curl -s -m 15 "${KEY[@]}" "http://$IP/ota/state" || true)
[ -n "$STATE" ] || { echo "the module at $IP does not answer"; exit 1; }
echo "before: $STATE"
if [ -z "$WANT" ]; then
  REV=$(curl -s -m 15 "${KEY[@]}" "http://$IP/sysinfo" | sed -n 's/.*"chip":{"rev":\([0-9][0-9]*\).*/\1/p')
  if [ -z "$REV" ]; then
    echo "this firmware does not report its chip: installing allchips (run again afterwards to pick by chip)"
    WANT=allchips
  else
    echo "chip revision $REV"
    if [ "$REV" -ge 3 ]; then WANT=rev3; else WANT=allchips; fi
  fi
fi
case "$WANT" in
  rev3)     APP=ctag-straempler-rev3.bin ;;
  allchips) APP=ctag-straempler-allchips.bin ;;
  *) echo "unknown image '$WANT' (allchips or rev3)"; exit 1 ;;
esac
[ -f "$APP" ] || { echo "$APP is not next to this script"; exit 1; }
send(){ curl -s -m 180 "${KEY[@]}" --data-binary @"$APP" -H "Content-Type: application/octet-stream" "http://$IP/ota" || true; }
echo "sending $APP"
RESP=$(send); echo "$RESP"
case "$RESP" in
  *'"ok":true'*) ;;
  *ota_begin*|*oom*)
    # too little internal memory for the update (a long session does this): a restart gives it back
    echo "the module is short of memory: restarting it and trying once more"
    curl -s -m 15 "${KEY[@]}" -X POST "http://$IP/reboot" >/dev/null || true
    sleep 25
    RESP=$(send); echo "$RESP"
    case "$RESP" in *'"ok":true'*) ;; *) echo "still refused: nothing was installed"; exit 1 ;; esac ;;
  *) echo "refused: nothing was installed"; exit 1 ;;
esac
echo "waiting for the restart..."
for i in $(seq 1 20); do
  sleep 4
  S=$(curl -s -m 6 "${KEY[@]}" "http://$IP/ota/state" 2>/dev/null || true)
  [ -n "$S" ] && { echo "after:  $S"; exit 0; }
done
echo "the module has not answered yet: check it"; exit 1
