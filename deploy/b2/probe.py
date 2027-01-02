"""仅在独立的 B2 实验栈中创建一组随机测试数据，跨进程验证共享状态。"""

import base64
import hashlib
import json
import os
from pathlib import Path
import subprocess as sp
import shutil
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
LAB = ROOT / "build/b2/docker-lab"
# 仅允许两种已登记的隔离目标。避免在用户的其他 context 上误写测试数据。
context = os.environ.get("DOCKER_CONTEXT")
override = []
if os.environ.get("B2_VPS") == "1" and context == "default":
    if not Path("/etc/debian_version").exists() or not Path("/etc/debian_version").read_text().startswith("13"):
        raise SystemExit("仅在 Debian 13 实验机执行")
    override = ["-f", ROOT / "deploy/b2/vps.yaml"]
elif context == "colima-mcd-b2" and os.environ.get("B2_VPS", "0") == "0":
    if os.environ.get("B2_HOST_ORIGIN") == "1":
        override = ["-f", ROOT / "deploy/b2/host-origin.yaml"]
else:
    raise SystemExit("拒绝向未登记的 Docker 环境写入")
compose = ["docker-compose"] if shutil.which("docker-compose") else ["docker", "compose"]


def encoded(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=")


def token(user):
    header = encoded(b'{"alg":"RS256","typ":"JWT"}')
    claims = dict(sub=str(user), iss="mooncake-auth", aud="mooncake-disk", exp=int(time.time()) + 180)
    message = header + b"." + encoded(json.dumps(claims).encode())
    sig = sp.check_output(["openssl", "dgst", "-sha256", "-sign", LAB / "jwt.key"], input=message)
    return (message + b"." + encoded(sig)).decode()


def request(port, path, method="GET", body=None, expected=200, user=42, extra=()):
    # JWT 只通过标准输入传给 curl，避免出现在进程参数和调试输出中。
    params = [f'header = "Authorization: Bearer {token(user)}"']
    if body is not None:
        kind = "application/octet-stream" if isinstance(body, bytes) else "application/json"
        params.append(f'header = "Content-Type: {kind}"')
        payload = body.decode() if isinstance(body, bytes) else json.dumps(body)
        params.append("data-binary = " + json.dumps(payload))
    params.extend("header = " + json.dumps(h) for h in extra)
    result = sp.run(
        [
            *compose,
            "-p",
            "mooncake-b2-lab",
            "--env-file",
            LAB / "lab.env",
            "-f",
            ROOT / "deploy/b2/compose.yaml",
            "-f",
            ROOT / "deploy/b2/lab.yaml",
            *override,
            "exec",
            "-T",
            "api-b",
            "curl",
            "-sS",
            "--max-time",
            "6",
            "-K",
            "-",
            "-X",
            method,
            "-w",
            "%{http_code}",
            f"http://127.0.0.1:{port}/api/v1/tenants" + path,
        ],
        input=("\n".join(params) + "\n").encode(),
        check=True,
        timeout=12,
        stdout=sp.PIPE,
    )
    status = int(result.stdout[-3:])
    if status != expected:
        raise RuntimeError(f"{port} {method} {path} 预期 {expected} 实际 {status}")
    return result.stdout[:-3]


a, b = 18081, 18082
group = json.loads(request(a, "", "POST", {"name": "lab-" + uuid.uuid4().hex}, 201))["tenant_id"]
root = f"/{group}"
folder = json.loads(request(b, root + "/folders/root"))["id"]
request(a, root + "/folders/root", expected=404, user=91)
request(b, root + "/folders/root", expected=404, user=91)
path = root + "/uploads/" + str(uuid.uuid4())
data = b"MoonCakeDisk-B2"
request(
    b,
    path,
    "PUT",
    dict(folder_id=folder, filename="probe", file_size_bytes=len(data), part_size_bytes=65536),
    201,
)
request(a, path + "/parts/0", "PUT", data, 201)
request(b, path + "/complete", "POST", dict(file_sha256=hashlib.sha256(data).hexdigest()), 202)
for attempt in range(30):
    if json.loads(request(b, path))["data"]["verification_status"] == "verified":
        break
    time.sleep(0.2)
else:
    raise RuntimeError("B 提交后 A 未完成校验")
headers = ["Idempotency-Key: " + str(uuid.uuid4())]
results = [
    json.loads(request(port, path + "/publish", "POST", dict(base_version_id=None), 201, extra=headers))
    for port in (a, b)
]
if results[0] != results[1]:
    raise RuntimeError("跨 API 重放结果不一致")
item = results[0]["data"]
url = root + f"/files/{item['file_id']}/content?version_id={item['version_id']}"
if request(b, url, expected=206, extra=["Range: bytes=5-"]) != data[5:]:
    raise RuntimeError("固定版尾段错误")
print("Docker 跨节点目录、拒绝越权、分片写入、单消费者校验、发布重放与 206 通过", group)
