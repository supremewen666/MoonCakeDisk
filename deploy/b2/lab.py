"""生成本机临时材料。仅首次安装时签发，拒绝覆盖旧实验的凭据。"""

from pathlib import Path
import secrets
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/course"))
from check_gateway import certificates  # noqa: E402

work = ROOT / "build/b2/docker-lab"
work.mkdir(mode=0o700, parents=True, exist_ok=False)
tls = work / "tls"
tls.mkdir()
certificates(work)
for item in ("server.key", "server.crt", "ca.crt"):
    shutil.copy(work / item, tls / item)
subprocess.run(["openssl", "genrsa", "-out", work / "jwt.key", "2048"], check=True)
subprocess.run(
    ["openssl", "rsa", "-in", work / "jwt.key", "-pubout", "-out", work / "public.pem"], check=True
)
pg, s3 = secrets.token_hex(24), secrets.token_hex(24)
(work / "public.pem").chmod(0o644)
(work / "service.env").write_text(f"""PGHOST=127.0.0.1
PGPORT=15432
PGDATABASE=postgres
PGUSER=postgres
PGPASSWORD={pg}
MCD_S3_ENDPOINT=http://127.0.0.1:19000
MCD_S3_BUCKET=mcd-lab
MCD_S3_REGION=us-east-1
MCD_S3_ACCESS_KEY=mcdlab
MCD_S3_SECRET_KEY={s3}
MCD_REDIS_PORT=16379
MCD_L1_ENTRIES=1024
""")
(work / "lab.env").write_text(f"""B2_LAB={work}
B2_DB_PASSWORD={pg}
B2_S3_PASSWORD={s3}
MCD_API_IMAGE=mooncakedisk:b2-lab
MCD_SERVICE_ENV={work}/service.env
MCD_JWT_PUBLIC={work}/public.pem
MCD_EDGE_TLS={tls}
""")
# 不能把目录中所有 SQL 交给 entrypoint，参数化业务查询不能当迁移执行。
with (work / "init.sql").open("w") as output:
    for number in (1, 5, 6, 7, 9, 10, 11, 12, 13, 14):
        if number == 12:
            print("ALTER DATABASE postgres SET mooncake.default_quota_bytes='1073741824';", file=output)
        (script,) = (ROOT / "sql").glob(f"{number:03}_*.sql")
        print(script.read_text(), file=output)
(work / "init.sql").chmod(0o644)
for file in ("service.env", "lab.env"):
    (work / file).chmod(0o600)
print(work)
