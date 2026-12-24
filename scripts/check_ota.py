"""运行设备 OTA升级确认策略与 UI 命中规则的主机回归；不连接平台。"""
import argparse
from pathlib import Path
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cc", default=shutil.which("tcc"), help="本机 C 编译器路径")
    args = parser.parse_args()
    if not args.cc:
        raise SystemExit("请用 --cc 指定已安装的 C 编译器（TCC / GCC / Clang）")
    root = Path(__file__).resolve().parents[1]
    output = root / "work/device-ota"
    output.mkdir(parents=True, exist_ok=True)
    executable = output / "ota-checks.exe"
    sources = [
        "-Imanaged_components/espressif__cjson/cJSON",
        "tests/device_ota_checks.c",
        "tests/device_handshake_checks.c",
        "tests/device_mqtt_checks.c",
        "main/device_handshake.c",
        "main/device_mqtt_protocol.c",
        "main/device_handshake_http.c",
        "managed_components/espressif__cjson/cJSON/cJSON.c",
    ]
    base = [args.cc, "-std=c11", "-Wall", "-Werror", "-Imanaged_components/espressif__cjson/cJSON"]
    with (output / "checks.log").open("w", encoding="utf-8") as log:
        for source in ("tests/device_ota_checks.c", "tests/device_handshake_checks.c",
                       "tests/device_mqtt_checks.c"):
            target = output / (Path(source).stem + ".exe")
            command = [*base, "-o", str(target), source,
                       "main/device_handshake.c", "main/device_mqtt_protocol.c",
                       "main/device_handshake_http.c",
                       "managed_components/espressif__cjson/cJSON/cJSON.c"]
            result = subprocess.run(command, cwd=root, text=True, encoding="utf-8",
                                    errors="replace", stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            log.write(f"== {source} ==\n{result.stdout}\n")
            print(result.stdout, end="")
            if result.returncode:
                raise SystemExit(result.returncode)
            result = subprocess.run([str(target)], cwd=root, text=True, encoding="utf-8",
                                    errors="replace", stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            log.write(result.stdout)
            print(result.stdout, end="")
            if result.returncode:
                raise SystemExit(result.returncode)


if __name__ == "__main__":
    main()
