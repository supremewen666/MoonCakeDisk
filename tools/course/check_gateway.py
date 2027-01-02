"""独立 CA、双向 TLS 和真实 Nginx。测试客户端验证服务器 IP 和签名。"""

import concurrent.futures
import contextlib
import json
import os
from pathlib import Path
import shutil
import ssl
import subprocess as sp
import threading
import time

from check_cluster import connect, exchange, free_port, ready, stop

ROOT = Path(__file__).resolve().parents[2]


def certificates(work):
    def run(*args):
        sp.run(["openssl", *args], cwd=work, check=True, capture_output=True, timeout=10)

    run(
        "req",
        "-new",
        "-x509",
        "-newkey",
        "ec",
        "-pkeyopt",
        "ec_paramgen_curve:P-256",
        "-nodes",
        "-keyout",
        "ca.key",
        "-out",
        "ca.crt",
        "-days",
        "1",
        "-subj",
        "/CN=B2",
        "-addext",
        "basicConstraints=critical,CA:TRUE",
        "-addext",
        "keyUsage=critical,keyCertSign,cRLSign",
        "-addext",
        "subjectKeyIdentifier=hash",
    )
    for i, name in enumerate(("server", "tenant-1", "tenant-4"), 1):
        run(
            "req",
            "-new",
            "-newkey",
            "ec",
            "-pkeyopt",
            "ec_paramgen_curve:P-256",
            "-nodes",
            "-keyout",
            name + ".key",
            "-out",
            name + ".csr",
            "-subj",
            "/CN=" + name,
        )
        (work / "ext").write_text(
            "subjectAltName=IP:127.0.0.1\nextendedKeyUsage=serverAuth\n"
            if i == 1
            else "extendedKeyUsage=clientAuth\n"
        )
        with (work / "ext").open("a") as ext:
            ext.write("authorityKeyIdentifier=keyid:always\nsubjectKeyIdentifier=hash\n")
        run(
            "x509",
            "-req",
            "-in",
            name + ".csr",
            "-CA",
            "ca.crt",
            "-CAkey",
            "ca.key",
            "-days",
            "1",
            "-set_serial",
            str(i),
            "-extfile",
            "ext",
            "-out",
            name + ".crt",
        )

    def client(name):
        ctx = ssl.create_default_context(cafile=str(work / "ca.crt"))
        ctx.load_cert_chain(work / (name + ".crt"), work / (name + ".key"))
        return ctx

    return client("tenant-1"), client("tenant-4")


class Gateway:
    def __init__(self, stack, tmp, a, b, measure):
        self.a, self.b = a, b
        work = tmp / "edge"
        (work / "logs").mkdir(parents=True)
        self.client, self.other = certificates(work)
        self.port, self.fallback = free_port(), free_port()
        template = (ROOT / "deploy/b2/nginx.conf.in").read_text()
        # 短测提高限流阈值，让样本比较代理开销。普通验收固定 10 r/s。
        for key, value in dict(
            A=a, B=b, FALLBACK=self.fallback, PORT=self.port, RATE=10000 if measure else 10
        ).items():
            template = template.replace("@" + key + "@", str(value))
        (work / "nginx.conf").write_text(template)
        exe = os.getenv("NGINX_BIN") or shutil.which("nginx") or ROOT / "build/b2/nginx/sbin/nginx"
        args = [exe, "-p", str(work) + "/", "-c", "nginx.conf"]
        sp.run([*args, "-t"], check=True)
        proc = sp.Popen([*args, "-g", "daemon off;"])
        stack.callback(stop, proc)
        ready(proc, self.port, self.client)

    def before_a(self, auth, require):
        for _ in range(2):
            status, h, _ = exchange(self.port, "/health", auth, self.client)
            require(status == 200, "网关探测失败")
            if h["X-Route"] == f"127.0.0.1:{self.b}":
                return
        raise AssertionError("未观察到 B")

    def verify(self, stage, path, auth, stranger, data, version, require, server, peer, launch, measure):
        if measure:
            return self.benchmark(path, auth, data, version, require)
        if stage == "8.1":
            routes = set()
            for token, interval, expected in (
                (auth, "bytes=65531-65540", 206),
                (auth, "bytes=0-0", 206),
                (None, "bytes=0-", 401),
                (stranger, "bytes=0-", 404),
                (auth, "bytes=999999-", 416),
            ):
                headers = {"Range": interval, "X-Tenant-Id": "4"}
                direct = exchange(self.a, path, token, **headers)
                status, h, body = exchange(self.port, path, token, self.client, **headers)
                require(
                    status == direct[0] == expected
                    and body == direct[2]
                    and h["X-Gateway-Request"]
                    and all(
                        h[k] == direct[1][k]
                        for k in ("Content-Range", "X-Version-Id", "WWW-Authenticate", "Content-Length")
                    ),
                    f"8.1 {interval} 直连 {direct[0]} 代理 {status}",
                )
                routes.add(h["X-Route"])
            require(routes == {f"127.0.0.1:{p}" for p in (self.a, self.b)}, "8.1 未轮询两端")
            print("8.1", sorted(routes), "206/401/404/416 一致")
            return

        # 持久连接内施压，持续更换不可信租户头，额度只能取自 CA 核验的客户端身份。
        with contextlib.closing(connect(self.port, self.client)) as conn:
            rejected = 0
            for i in range(40):
                conn.request("GET", "/health", headers={"X-Tenant-Id": str(i)})
                r = conn.getresponse()
                r.read()
                require(r.status in (200, 429), "8.3 非预期限流状态")
                if r.status == 429:
                    require(not r.getheader("X-Route"), "限流请求到达 API")
                    rejected += 1
            require(0 < rejected < 40, "未验证准入和拒绝")
        require(
            exchange(self.port, "/api/v1/tenants/4/folders/root", stranger, self.other)[0] == 200,
            "另一个租户受限",
        )
        require(exchange(self.port, path, auth, self.other)[0] == 403, "借用其他租户额度")
        # 40 次突发用尽了企业 1 的令牌。等足 burst/rate，防止以 429 代替熔断。
        time.sleep(1.8)
        for proc in (server, peer):
            proc.kill()
            proc.wait(2)
        start = time.monotonic()
        attempts = []
        for _ in range(10):
            status, h, _ = exchange(self.port, path, auth, self.client)
            require(status == 503, f"双节点停机期预期 503，实际 {status}")
            chain = h["X-Route"].split(", ")
            require(chain[-1] == f"127.0.0.1:{self.fallback}", "未使用备用拒绝端点")
            attempts.extend(chain[:-1])
        require(
            sorted(attempts) == sorted(f"127.0.0.1:{p}" for p in (self.a, self.b))
            and time.monotonic() - start < 2,
            f"8.3 冷却期调用错误 {attempts}",
        )
        launch(self.b)
        restored = time.monotonic()
        while time.monotonic() - start < 4:
            status, h, body = exchange(self.port, path, auth, self.client, Range="bytes=0-0")
            if status == 206:
                require(
                    body == data[:1] and h["X-Version-Id"] == version and h["X-Route"].endswith(f":{self.b}"),
                    "恢复版本不符",
                )
                print(
                    "8.3 rejected",
                    rejected,
                    "of 40, attempts",
                    attempts,
                    "recovery_ms",
                    round(1000 * (time.monotonic() - restored)),
                )
                return
            require(status == 503, "探测出现非预期状态")
            time.sleep(0.15)
        raise AssertionError("8.3 未在 4s 内恢复")

    def benchmark(self, path, auth, data, version, require):
        # 每个线程独占一条长连接。完成响应后才发下一次，有失败则整组作废。
        for name, ports, tls in (
            ("single", [self.a], None),
            ("dual", [self.a, self.b], None),
            ("gateway", [self.port], self.client),
        ):
            warm = threading.Barrier(4, timeout=5)

            def worker(index):
                samples = []
                with contextlib.closing(connect(ports[index % len(ports)], tls)) as conn:
                    for i in range(110):
                        if i == 10:
                            warm.wait()
                        start = time.perf_counter()
                        conn.request("GET", path, headers={"Authorization": auth, "Range": "bytes=0-0"})
                        r = conn.getresponse()
                        ok = (
                            r.read() == data[:1]
                            and r.status == 206
                            and r.getheader("X-Version-Id") == version
                        )
                        end = time.perf_counter()
                        require(ok, f"{name} 压测失败 {r.status}")
                        if i >= 10:
                            samples.append((start, end))
                return samples

            with concurrent.futures.ThreadPoolExecutor(4) as pool:
                rows = sum(pool.map(worker, range(4)), [])
            duration = max(t for _, t in rows) - min(t for t, _ in rows)
            ms = sorted(round((end - start) * 1000, 3) for start, end in rows)
            print(
                "B2_PERF",
                json.dumps(
                    dict(
                        mode=name,
                        seconds=duration,
                        qps=400 / duration,
                        p50=ms[199],
                        p95=ms[379],
                        p99=ms[395],
                        ms=ms,
                    )
                ),
                flush=True,
            )
