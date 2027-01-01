import argparse
import hashlib


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--models", required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()

    with open(args.models, "rb") as file:
        model_data = file.read()

    digest = hashlib.sha256(model_data).digest()
    lines = ["/* Generated wake model image */", ".data", ".section .rodata.embedded", ""]
    lines.append(f"/* sha256: {digest.hex()} */")
    lines.append(".global _binary_wake_model_bin_start")
    lines.append("_binary_wake_model_bin_start:")
    for offset in range(0, len(model_data), 16):
        lines.append(".byte " + ", ".join(f"0x{byte:02x}" for byte in model_data[offset:offset + 16]))
    lines.append("")
    lines.append(".global _binary_wake_model_bin_end")
    lines.append("_binary_wake_model_bin_end:")
    lines.append("")
    lines.append(".global _binary_wake_model_bin_length")
    lines.append("_binary_wake_model_bin_length:")
    lines.append(f".long {len(model_data)}")
    lines.append("")
    with open(args.output, "wb") as file:
        file.write("\n".join(lines).encode("ascii"))


if __name__ == "__main__":
    main()
