#!/bin/sh
# 只在显式选择的隔离 context 中运行。默认动作只检查配置，不操作运行中的容器。
set -eu
cd "$(dirname "$0")/../.."
lab=build/b2/docker-lab
if [ ! -f "$lab/lab.env" ]; then
    python3 deploy/b2/lab.py
fi
compose_cli() {
    if command -v docker-compose >/dev/null 2>&1; then
        docker-compose "$@"
    else
        docker compose "$@"
    fi
}
b2_compose() {
    if [ "${B2_VPS:-0}" = 1 ]; then
        set -- -f deploy/b2/vps.yaml "$@"
    fi
    if [ "${B2_HOST_ORIGIN:-0}" = 1 ]; then
        set -- -f deploy/b2/host-origin.yaml "$@"
    fi
    compose_cli -p mooncake-b2-lab --env-file "$lab/lab.env" \
        -f deploy/b2/compose.yaml -f deploy/b2/lab.yaml "$@"
}
case "${1:-config}" in
    config) b2_compose config --quiet; b2_compose config --services; exit 0 ;;
    up|resume|ps|smoke|probe|down) ;;
    *) echo "用法 sh deploy/b2/lab.sh [config|up|resume|ps|smoke|probe|down]" >&2; exit 2 ;;
esac
: "${DOCKER_CONTEXT:?请先显式设置独立实验 context}"
docker --context "$DOCKER_CONTEXT" info >/dev/null
case "$1" in
    up|resume)
        # resume 只复用已构建的本地镜像，重新构建须显式使用 up。
        if [ "$1" = up ]; then b2_compose build api-a; fi
        b2_compose up --no-build -d --wait --wait-timeout 180
        sh deploy/b2/lab.sh smoke ;;
    probe) exec python3 deploy/b2/probe.py ;;
    ps) b2_compose ps --all ;;
    smoke)
        # 从同一网络命名空间探测，避免误把 macOS 的 127.0.0.1 当成 VM 回环。
        for service in api-a api-b; do
            b2_compose exec -T "$service" sh -ec 'curl -fsS --max-time 3 "http://127.0.0.1:$MCD_PORT/health"'
        done
        # 临时客户端证书通过 stdin 交给短生命周期的探测进程，不挂载 CA 私钥。
        cat "$lab/tenant-1.crt" "$lab/tenant-1.key" "$lab/ca.crt" |
            b2_compose run --rm --no-deps -T --entrypoint /bin/sh bucket -ec '
                umask 077
                work=$(mktemp -d)
                cd "$work"
                awk "/BEGIN/{n++} {print > (n \".pem\")}"
                for n in 1 2; do
                    curl -fsS --max-time 5 --cert 1.pem --key 2.pem --cacert 3.pem -D - https://127.0.0.1:18443/health
                done' > "$lab/smoke.log"
        grep -i '^X-Route: 127.0.0.1:18081' "$lab/smoke.log"
        grep -i '^X-Route: 127.0.0.1:18082' "$lab/smoke.log" ;;
    down) b2_compose down ;;
esac
