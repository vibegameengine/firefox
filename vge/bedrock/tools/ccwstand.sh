set -u
LABEL=$1
MODE=${2:-host}
STAND=${STAND:-ccw-arg}
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE/../test"
python -m http.server 18431 --bind localhost > /dev/null 2>&1 &
A=$!
python -m http.server 18432 --bind localhost > /dev/null 2>&1 &
B=$!
trap 'kill $A $B 2>/dev/null' EXIT
for i in $(seq 50); do
  curl -s -o /dev/null "http://localhost:18431/$STAND-top.html" && curl -s -o /dev/null "http://localhost:18432/$STAND-frame.html" && break
done
cd "$HERE/.."
URL="http://${TOPHOST:-localhost}:18431/$STAND-top.html"
if [ "$MODE" = firefox ]; then
  python tools/firefoxconsole.py "$LABEL" "$URL" "$3" --seconds 20 > /dev/null 2>&1
else
  VGE_V8_FLAGS=--expose-gc VGE_BINDING_STATS=1 python tools/check.py "$LABEL" "$URL" --seconds 20 > /dev/null 2>&1
fi
grep -E "ccwarg|ccwretain" "results/$LABEL.log" | sed 's/^console.log: //'
