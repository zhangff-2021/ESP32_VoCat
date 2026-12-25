"""交互式写入设备身份到 NVS device_boot/config。

在 ESP-IDF 终端（已执行 export.ps1）运行：
    python scripts/inject_device_boot.py --port COM7
也可加参数免交互：
    python scripts/inject_device_boot.py --device-id dev_xxx --psk xxx --port COM7 --yes

说明：
- 会先备份当前 NVS 分区到 build/nvs_backup_<时间戳>.bin，可用 esptool 写回恢复。
- 写入会覆盖整个 NVS 分区（默认 0x9000，大小取 partitions.csv 的 nvs 行），
  因此原 Wi-Fi 配网、音量等 NVS 数据会被重置，设备重启后可能需要重新配网。
- 临时 CSV 与分区镜像在写入结束后自动删除，避免 PSK 明文残留在磁盘。
"""
import argparse
import csv
import getpass
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from datetime import datetime

ROOT = Path(__file__).resolve().parents[1]


def find_nvs_partition():
    with (ROOT / "partitions.csv").open(encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = [p.strip() for p in line.split(",")]
            if parts[0] == "nvs":
                offset = int(parts[3], 0) if parts[3].startswith("0x") else int(parts[3])
                size = int(parts[4], 0) if parts[4].startswith("0x") else int(parts[4])
                return offset, size
    raise SystemExit("partitions.csv 中未找到 nvs 分区")


def find_nvs_generator():
    idf_path = os.environ.get("IDF_PATH")
    if not idf_path:
        for candidate in (r"D:\work\xiaozhi-esp32\xiaozhi-esp32-main\esp-idf", r"C:\esp\esp-idf"):
            if Path(candidate, "components/nvs_flash").is_dir():
                idf_path = candidate
                break
    if not idf_path:
        raise SystemExit("未找到 IDF_PATH，请先执行 ESP-IDF export.ps1")
    gen = Path(idf_path) / "components" / "nvs_flash" / "nvs_partition_generator" / "nvs_partition_gen.py"
    if not gen.is_file():
        raise SystemExit(f"找不到 nvs_partition_gen.py：{gen}")
    return gen


def run(cmd):
    print("+", " ".join(str(c) for c in cmd))
    subprocess.run([str(c) for c in cmd], check=True)


def main():
    offset, size = find_nvs_partition()
    parser = argparse.ArgumentParser(description="写入 NVS device_boot/config 设备身份")
    parser.add_argument("--device-id", help="平台登记的 device_id（不填则交互输入）")
    parser.add_argument("--psk", help="平台签发的 PSK（不填则隐藏式交互输入）")
    parser.add_argument("--server-url", default="https://119.29.215.114", help="HTTP 握手服务基础地址")
    parser.add_argument("--device-model", default="esp32s3", help="板型（须与固件 board 匹配）")
    parser.add_argument("--port", default="COM7", help="串口号，默认 COM7")
    parser.add_argument("--yes", action="store_true", help="跳过确认直接写入")
    args = parser.parse_args()

    device_id = args.device_id or input("device_id: ").strip()
    if not re.fullmatch(r"[A-Za-z0-9_.:-]{1,64}", device_id):
        raise SystemExit("device_id 格式非法")
    psk = args.psk or getpass.getpass("psk（输入不回显）: ").strip()
    if not psk:
        raise SystemExit("psk 不能为空")

    config_json = json.dumps({
        "enabled": True,
        "server_url": args.server_url,
        "device_id": device_id,
        "device_model": args.device_model,
        "psk": psk,
        "allow_insecure_http": False,
    }, ensure_ascii=False, separators=(",", ":"))

    print(f"\n目标串口: {args.port}，NVS 地址: 0x{offset:x}（大小 0x{size:x}）")
    print(f"写入身份: device_id={device_id} server_url={args.server_url} model={args.device_model}")
    print("注意：会覆盖整个 NVS 分区（Wi-Fi 配网等需重新设置）。")
    if not args.yes and input("确认写入？输入 yes 继续: ").strip().lower() != "yes":
        print("已取消。")
        return

    backup_dir = ROOT / "build"
    backup_dir.mkdir(parents=True, exist_ok=True)
    backup = backup_dir / f"nvs_backup_{datetime.now():%Y%m%d_%H%M%S}.bin"
    run([sys.executable, "-m", "esptool", "--chip", "esp32s3", "-p", args.port,
         "read-flash", hex(offset), hex(size), str(backup)])
    print(f"原 NVS 已备份: {backup}")

    gen = find_nvs_generator()
    with tempfile.TemporaryDirectory(prefix="device_boot_nvs_") as tmp:
        csv_path = Path(tmp) / "device_boot.csv"
        bin_path = Path(tmp) / "nvs_device_boot.bin"
        with csv_path.open("w", newline="", encoding="utf-8") as f:
            writer = csv.writer(f)
            writer.writerow(["key", "type", "encoding", "value"])
            writer.writerow(["device_boot", "namespace", "", ""])
            writer.writerow(["config", "data", "string", config_json])
        run([sys.executable, str(gen), "generate", str(csv_path), str(bin_path), hex(size)])
        run([sys.executable, "-m", "esptool", "--chip", "esp32s3", "-p", args.port,
             "write-flash", hex(offset), str(bin_path)])
    print("写入完成，临时明文文件已清理。设备已复位；请确认串口日志出现 'via NVS'。")


if __name__ == "__main__":
    main()
