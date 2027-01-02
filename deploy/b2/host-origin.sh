#!/bin/sh
# 仅为本机 Colima 实验转发宿主的独立 MinIO。两端都固定回环，不向局域网发布。
set -eu
cd "$(dirname "$0")/../.."
lab=build/b2/docker-lab
test -x build/dev/bin/minio
secret=$(sed -n 's/^B2_S3_PASSWORD=//p' "$lab/lab.env")
test -n "$secret"
MINIO_ROOT_USER=mcdlab MINIO_ROOT_PASSWORD="$secret" MINIO_BROWSER=off \
  build/dev/bin/minio server "$lab/objects" --address 127.0.0.1:19000 > "$lab/origin.log" 2>&1 &
origin=$!
cleanup_lab_origin() {
    if [ -n "${tunnel:-}" ]; then kill "$tunnel" 2>/dev/null || true; fi
    kill "$origin" 2>/dev/null || true
    wait || true
}
trap cleanup_lab_origin EXIT
trap 'exit 1' INT TERM
curl -fsS --max-time 5 --retry 5 --retry-connrefused --retry-delay 1 http://127.0.0.1:19000/minio/health/ready
kill -0 "$origin"
ssh -F "$HOME/.colima/_lima/colima-mcd-b2/ssh.config" -S none -N -o ExitOnForwardFailure=yes \
  -R 127.0.0.1:19000:127.0.0.1:19000 lima-colima-mcd-b2 &
tunnel=$!
colima ssh --profile mcd-b2 -- curl -fsS --max-time 5 --retry 5 --retry-connrefused --retry-delay 1 http://127.0.0.1:19000/minio/health/ready
kill -0 "$tunnel"
echo 'Colima 内 MinIO 已就绪'
wait "$tunnel"
