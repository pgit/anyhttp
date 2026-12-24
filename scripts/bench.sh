#!/usr/bin/env bash
#
# Runs h2load against the standalone server of the release build, build-release/, over HTTP/1.1,
# HTTP/2 and HTTP/3 (all TLS), and prints a summary table. The server runs on Corosio's event loop,
# and then on Asio's (server --loop asio), through the bridge in include/anyhttp/ext/asio/: one
# binary, so that the event loop is all that differs. Each row names the server program, its event
# loop and the protocol implementation: Boost.HTTP for HTTP/1.1, nghttp2 (or nghttp2v2) for HTTP/2,
# ngtcp2+nghttp3 for HTTP/3.
#
# nghttpd, if it is on the PATH, runs the HTTP/2 rows as a reference: the same nghttp2, on OpenSSL
# as well, serving files. Its document root has "Hello, World!" for / and the repo's test/ for
# /test/*, like the server program; any other path is a 404 there, counted as failed. With -t it
# gets as many workers, an event loop each, to which its accepting thread hands the connections
# round robin -- closer to -i than to one shared context.
#
# With -2 the build over nghttp2 version 2, the rewrite, runs an HTTP/2 row on each event loop as
# well: build-h2v2-release/, so that the HTTP/2 library is all that differs from the nghttp2 row of
# the same loop. Only HTTP/2 -- its HTTP/1.1 and HTTP/3 are the same backends as the other rows'.
# nghttpd-v2, the nghttpd of nghttp2 version 2, if it is on the PATH, then runs as their reference,
# the way nghttpd does for version 1. The devcontainer has it, see .devcontainer/base/Dockerfile.
#
# On a terminal the event loops and implementations are in colour, corosio orange, asio blue and
# nghttpd grey, and so are the ratios (rel) that differ from corosio by more than 5%, green or red.
# NO_COLOR turns that off.
#
# Usage: scripts/bench.sh [-D seconds | -n requests] [-c clients] [-m streams] [-M depth] [-t threads] [-i]
#                         [-p port] [-u path] [-P] [-2] [-B] [-N] [-v]
#
#   -D  duration of each run in seconds (default 10)
#   -n  instead of a duration, an exact number of requests per run, across all clients (at least
#       as many as there are clients)
#   -c  number of h2load clients (default 8)
#   -m  max concurrent streams per client for h2 and h3 (default 10)
#   -M  h1 pipelining: requests in flight per connection (default 1, no pipelining)
#   -t  threads the servers run on (default 1); h2load gets as many, up to the clients
#   -i  independent: an I/O context and a server per thread, sharing the port (SO_REUSEPORT),
#       instead of one context on all threads with a strand per connection
#   -p  port (default 18080)
#   -u  request path (default /)
#   -P  plaintext: HTTP/1.1 and HTTP/2 (prior knowledge) without TLS; no HTTP/3
#   -2  also run the nghttp2 version 2 build and nghttpd-v2, for HTTP/2
#   -B  don't build the servers first (otherwise a missing tree is configured with
#       scripts/configure.sh, and one from before the ASIO runtime was removed is configured afresh)
#   -N  leave out nghttpd and nghttpd-v2
#   -v  print the command line that starts each server
#
# Run from anywhere; the servers are started in the repo root so they find their TLS material.
# Raw h2load output and server logs are kept in a temporary directory, printed at the end.
#
set -euo pipefail

duration=10
requests=
clients=8
streams=10
pipeline=1
threads=1
port=18080
path=/
build=1
nghttpd=1
h2v2=0
verbose=0
scheme=https
independent=()

while getopts "D:n:c:m:M:t:ip:u:P2BNvh" opt; do
   case $opt in
   D) duration=$OPTARG requests= ;;
   n) requests=$OPTARG ;;
   c) clients=$OPTARG ;;
   m) streams=$OPTARG ;;
   M) pipeline=$OPTARG ;;
   t) threads=$OPTARG ;;
   i) independent=(--independent) ;;
   p) port=$OPTARG ;;
   u) path=$OPTARG ;;
   P) scheme=http ;;
   2) h2v2=1 ;;
   B) build=0 ;;
   N) nghttpd=0 ;;
   v) verbose=1 ;;
   *) sed -n '/^set /q; 3,$p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
   esac
done

# h2load ignores -n when -D is given, so a run is measured by one or the other
if [[ -n $requests ]]; then
   if ! [[ $requests =~ ^[0-9]+$ ]] || ((requests < clients)); then
      echo "error: -n wants a number of requests no smaller than the clients ($clients)" >&2
      exit 2
   fi
   measure=(-n "$requests")
else
   measure=(-D "$duration")
fi

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"

# A server here is one build on one event loop, or nghttpd of nghttp2 version 1 or 2 (the program of
# that name on the PATH): what it is made of is in the columns of the table.
declare -A trees=([corosio]=build-release [asio]=build-release
   [corosio-h2v2]=build-h2v2-release [asio-h2v2]=build-h2v2-release)
declare -A program=([corosio]=anyhttp [asio]=anyhttp [corosio-h2v2]=anyhttp [asio-h2v2]=anyhttp
   [nghttpd]=nghttpd [nghttpd-v2]=nghttpd)
declare -A loop=([corosio]=corosio [asio]=asio [corosio-h2v2]=corosio [asio-h2v2]=asio
   [nghttpd]=libev [nghttpd-v2]=libev)
declare -A impl=([h1]=boost.http [h2]=nghttp2 [h3]=ngtcp2+nghttp3 [corosio-h2v2,h2]=nghttp2v2
   [asio-h2v2,h2]=nghttp2v2 [nghttpd-v2,h2]=nghttp2v2)

# Prints the implementation of protocol $2 in server $1
impl_of() {
   if [[ -v impl[$1,$2] ]]; then echo "${impl[$1,$2]}"; else echo "${impl[$2]}"; fi
}

# SGR colours (256-colour palette) of the event loops, of nghttpd, and of the implementations
declare -A color=([corosio]='38;5;208' [asio]='38;5;33' [libev]='38;5;245'
   [nghttpd]='38;5;245' [boost.http]='38;5;141' [nghttp2]='38;5;37' [nghttp2v2]='38;5;44'
   [ngtcp2+nghttp3]='38;5;170' [better]='38;5;70' [worse]='38;5;160')
color_out=0 color_err=0
if [[ ! -v NO_COLOR ]]; then
   [[ -t 1 ]] && color_out=1
   [[ -t 2 ]] && color_err=1
fi

# Prints $3 padded to $2 columns, in the colour of $4 (default: of $3) if $1 is 1. Padding first,
# so that the escape sequences do not count towards the width.
paint() {
   local text key=${4:-$3}
   printf -v text "%-${2}s" "$3"
   if (($1)) && [[ -v color[$key] ]]; then
      printf '\e[%sm%s\e[0m' "${color[$key]}" "$text"
   else
      printf '%s' "$text"
   fi
}

# Prints the columns that tell the servers apart: the program and event loop of server $2 and its
# implementation of protocol $3, in colour if $1 is 1
columns() {
   paint "$1" 8 "${program[$2]}"
   printf ' '
   paint "$1" 8 "${loop[$2]}"
   printf ' '
   paint "$1" 15 "$(impl_of "$2" "$3")"
}
protocols=(h1 h2 h3)
[[ $scheme == http ]] && protocols=(h1 h2)
servers=(corosio asio)
((h2v2)) && servers+=(corosio-h2v2 asio-h2v2)
if ((nghttpd)); then
   references=(nghttpd)
   ((h2v2)) && references+=(nghttpd-v2)
   for server in "${references[@]}"; do
      if command -v "$server" >/dev/null; then
         servers+=("$server")
      else
         echo "warning: $server is not on the PATH, leaving it out" >&2
      fi
   done
fi

used=(build-release) # nghttpd and nghttpd-v2 come from the PATH
((h2v2)) && used+=(build-h2v2-release)
for tree in "${used[@]}"; do
   if ((build)); then
      if [[ ! -e $tree/CMakeCache.txt ]]; then
         echo "configuring $tree/ (scripts/configure.sh)" >&2
         scripts/configure.sh "$tree" >&2
      elif grep -qE '^(ANYHTTP_API:[^=]*=ASIO|TLS_LIBRARY:[^=]*=AWS-LC)$' "$tree/CMakeCache.txt"; then
         # From before the ASIO runtime was removed. The preset sets neither option, so what the
         # cache has of them would stay, and CMakeLists.txt refuses both.
         echo "configuring $tree/ afresh, it was for the ASIO runtime" >&2
         cmake --fresh --preset "$tree" >&2
      fi
      # Quiet when up to date: drop ninja's glob re-check and "no work to do", and announce the
      # build only once it has something else to say. A shell loop, not awk: mawk reads its input
      # in blocks, which holds the compiler's output back.
      cmake --build "$tree" --target server 2>&1 | {
         said=0
         while IFS= read -r line || [[ -n $line ]]; do
            case $line in
            *"Re-checking globbed directories"* | "ninja: no work to do.") continue ;;
            esac
            ((said)) || { echo "building $tree/ (server)"; said=1; }
            printf '%s\n' "$line"
         done
      } >&2
   elif [[ ! -x $tree/src/server ]]; then
      echo "error: $tree/src/server does not exist, run without -B" >&2
      exit 1
   fi
done

out=$(mktemp -d -t anyhttp-bench.XXXXXX)
server_pid=

# nghttpd's document root: what the server program answers on / and /test/*
docroot=$out/htdocs
mkdir "$docroot"
printf 'Hello, World!\n' >"$docroot/index.html"
ln -s "$root/test" "$docroot/test"

stop_server() {
   if [[ -n $server_pid ]]; then
      kill -TERM "$server_pid" 2>/dev/null || true
      wait "$server_pid" 2>/dev/null || true
      server_pid=
   fi
}
trap stop_server EXIT

# Starts server $1 (a build, nghttpd or nghttpd-v2) and waits until it listens: on TCP and UDP (on
# every thread with -i), nghttpd on TCP. A failed bind() aborts quietly, and h2load would then measure whatever
# else owns the port.
start_server() {
   local server=$1 log=$out/server-$1.log
   # With -i the servers bind with SO_REUSEPORT, and so would share the port with a leftover one.
   if ss -Hltun "sport = :$port" | grep -q .; then
      echo "error: port $port is in use:" >&2
      ss -ltunp "sport = :$port" >&2
      exit 1
   fi
   local cmd
   if [[ $server == nghttpd* ]]; then
      local listen=("$port" pki/out/server-key.pem pki/out/server-chain.pem)
      [[ $scheme == http ]] && listen=(--no-tls "$port")
      # 1 MiB windows like anyhttp; 100 concurrent streams is the default of both
      cmd=("$server" -n "$threads" -w 20 -W 20 -d "$docroot" "${listen[@]}")
   else
      cmd=("${trees[$server]}/src/server" -p "$port" -t "$threads" --loop "${loop[$server]}"
         "${independent[@]}")
   fi
   if ((verbose)); then
      local line
      printf -v line '%q ' "${cmd[@]}"
      echo "\$ ${line% }" >&2
   fi
   # Created here, not by the redirection: that happens in the child, which the first grep can beat.
   : >"$log"
   "${cmd[@]}" >"$log" 2>&1 &
   server_pid=$!
   for _ in $(seq 50); do
      if [[ $server == nghttpd* ]]; then
         # nghttpd logs nothing when it comes up
         ss -Hltnp "sport = :$port" | grep -q "pid=$server_pid," && return 0
      else
         (($(grep -c "UDP listening" "$log") == (${#independent[@]} ? threads : 1))) && return 0
      fi
      kill -0 "$server_pid" 2>/dev/null || break
      sleep 0.1
   done
   echo "error: $server did not come up on port $port, see $log" >&2
   exit 1
}

# Prints "req/s MB/s succeeded failed median p99" (latencies per request) from an h2load output
# file.
parse() {
   awk '
      /^finished in/ { rps = $4; mbs = $6; sub(/,$/, "", mbs) }
      /^requests:/   { ok = $8; failed = $10 }
      /^request +:/  { median = $5; p99 = $7 }
      END { printf "%s %s %s %s %s %s\n", rps, mbs, ok, failed, median, p99 }' "$1"
}

# h2load wants at least one client per thread
h2load_threads=$((threads < clients ? threads : clients))

declare -A results
for server in "${servers[@]}"; do
   start_server "$server"
   for proto in "${protocols[@]}"; do
      # nghttpd serves HTTP/2 only, and the h2v2 build differs from the other only in that
      [[ $server == @(nghttpd*|*-h2v2) && $proto != h2 ]] && continue
      args=("${measure[@]}" -c "$clients" -m "$streams" -t "$h2load_threads")
      case $proto in
      h1) args=(--h1 "${measure[@]}" -c "$clients" -m "$pipeline" -t "$h2load_threads") ;;
      h3) args+=(--h3) ;;
      esac
      log=$out/h2load-$server-$proto.log
      { printf '%-5s ' "$proto"; columns $color_err "$server" "$proto"; printf ' ... '; } >&2
      if h2load "${args[@]}" "$scheme://127.0.0.1:$port$path" >"$log" 2>&1; then
         results[$server,$proto]=$(parse "$log")
         echo "$(cut -d' ' -f1 <<<"${results[$server,$proto]}") req/s" >&2
      else
         results[$server,$proto]="- - - - - -"
         echo "h2load failed, see $log" >&2
      fi
   done
   stop_server
done

echo
measured="-D ${duration}s"
[[ -n $requests ]] && measured="-n $requests"
echo "h2load $measured -c $clients -m $streams -t $h2load_threads (h1: -m $pipeline)," \
   "$scheme://127.0.0.1:$port$path, server threads: $threads${independent:+ (independent)}"
echo
# rel is req/s relative to build-release/'s on corosio, of the same protocol, its own 1.00 included
row='%-5s %-8s %-8s %-15s %12s %5s %11s %10s %7s %9s %9s\n'
printf "$row" proto server loop impl req/s rel MB/s succeeded failed median p99
printf "$row" ----- -------- -------- --------------- ------------ ----- ----------- ---------- \
   ------- --------- ---------
for proto in "${protocols[@]}"; do
   a=$(cut -d' ' -f1 <<<"${results[corosio,$proto]:--}")
   for server in "${servers[@]}"; do
      [[ -v results[$server,$proto] ]] || continue
      read -r rps mbs ok failed median p99 <<<"${results[$server,$proto]}"
      ratio=- key=
      if [[ $a != - && $rps != - ]]; then
         ratio=$(awk -v a="$a" -v b="$rps" 'BEGIN { printf "%.2f", (a > 0 ? b / a : 0) }')
         key=$(awk -v r="$ratio" 'BEGIN { print (r >= 1.05 ? "better" : r <= 0.95 ? "worse" : "") }')
      fi
      # right-aligned like the numbers around it; paint would left-align it
      printf -v ratio '%5s' "$ratio"
      printf '%-5s %s %12s %s %11s %10s %7s %9s %9s\n' "$proto" \
         "$(columns $color_out "$server" "$proto")" "$rps" "$(paint $color_out 5 "$ratio" "$key")" \
         "$mbs" "$ok" "$failed" "$median" "$p99"
   done
done
echo
echo "logs: $out"
