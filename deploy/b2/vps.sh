#!/bin/sh
# 只允许在目标 Debian 上运行。预检不改变包管理器、SSH、交换空间或防火墙。
set -eu
cd "$(dirname "$0")/../.."
test "$(uname -s)" = Linux && test "$(uname -m)" = x86_64 || exit 2
grep -q '^13' /etc/debian_version || exit 2
export DOCKER_CONTEXT=default B2_VPS=1 B2_HOST_ORIGIN=0
unset DOCKER_HOST
case "${1:-preflight}" in
    preflight)
        df -h .
        free -h
        ss -lnt
        docker version
        docker info --format '{{.Architecture}}'
        docker compose version || docker-compose version
        docker buildx version
        docker ps --format '{{.Names}} {{.Ports}}'
        docker volume ls --filter label=com.docker.compose.project=mooncake-b2-lab ;;
    up|ps|smoke|down|config) exec sh deploy/b2/lab.sh "$1" ;;
    probe) exec python3 deploy/b2/probe.py ;;
    *) exit 2 ;;
esac
