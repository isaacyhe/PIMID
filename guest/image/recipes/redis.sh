# Recipe for build_rootfs.sh: Redis 7.2.4, static (libc malloc, no TLS), and
# /pimid/bin/redis-bench, which starts redis-server on the loopback device,
# runs redis-benchmark with its arguments between PIMID's ROI markers, then
# stops the server.
#   pimid-guest run --initrd DIR/redis.cpio.gz --guest-program /pimid/bin/redis-bench --roi program -- -t set,get -n 10000
RECIPE_SOURCES="https://download.redis.io/releases/redis-7.2.4.tar.gz 8d104c26a154b29fd67d6568b4f375212212ad41e0c2caa3d66480e78dbd3b59"

recipe_build() {
  local src="$1" root="$2"
  tar -xzf "$src/redis-7.2.4.tar.gz"
  # one make in src/ (several top-level targets would generate release.h concurrently)
  make -s -C redis-7.2.4/src -j"${JOBS:-8}" MALLOC=libc BUILD_TLS=no USE_SYSTEMD=no \
       LDFLAGS="-static" redis-server redis-cli redis-benchmark >/dev/null
  mkdir -p "$root/usr/bin" "$root/pimid/bin"
  for p in redis-server redis-cli redis-benchmark; do
    if readelf -l "redis-7.2.4/src/$p" | grep -q 'Requesting program interpreter'; then
      echo "redis recipe: $p is not static" >&2; return 1
    fi
    install -m 0755 "redis-7.2.4/src/$p" "$root/usr/bin/$p"
  done
  cat > "$root/pimid/bin/redis-bench" <<'SH'
#!/bin/sh
# redis-bench [redis-benchmark arguments]: one Redis server on 127.0.0.1:6379,
# the benchmark between PIMID's ROI markers (pimid-roi), then the server stops.
PATH=/bin:/sbin:/usr/bin:/usr/sbin:/pimid/bin; export PATH
redis-server --port 6379 --bind 127.0.0.1 --save "" --appendonly no --daemonize yes \
             --logfile /tmp/redis.log --dir /tmp >/dev/null || exit 1
n=0
until redis-cli -h 127.0.0.1 -p 6379 ping >/dev/null 2>&1; do
  n=$((n + 1)); [ $n -gt 500 ] && { echo "redis-bench: the server did not start" >&2; exit 1; }
  usleep 10000
done
pimid-roi begin
redis-benchmark -h 127.0.0.1 -p 6379 "$@"
rc=$?
pimid-roi end
redis-cli -h 127.0.0.1 -p 6379 shutdown nosave >/dev/null 2>&1
exit $rc
SH
  chmod 0755 "$root/pimid/bin/redis-bench"
}
