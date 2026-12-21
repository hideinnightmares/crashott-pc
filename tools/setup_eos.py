"""Unpacks the Epic Online Services (EOS) C SDK into thirdparty/eos/ and writes local EOS credentials.

Usage:
    python tools/setup_eos.py --sdk path/to/EOS-SDK-C-*.zip
    python tools/setup_eos.py --sdk auto --product-id ... --sandbox-id ... --deployment-id ... --client-id ... --client-secret ... [--bake]

Neither thirdparty/eos/ nor config/eos.toml / config/eos_local.h are tracked by git (.gitignore).
"""
import argparse
import shutil
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EOS_DIR = ROOT / "thirdparty" / "eos"


def find_sdk_zip(spec: str) -> Path | None:
    if spec and spec.lower() != "auto":
        p = Path(spec).expanduser().resolve()
        return p if p.is_file() else None
    downloads = Path.home() / "Downloads"
    if downloads.is_dir():
        candidates = sorted(downloads.glob("*EOS*SDK*.zip"), key=lambda x: x.stat().st_mtime, reverse=True)
        if candidates:
            return candidates[0]
    return None


def unpack_sdk(archive: Path) -> None:
    print(f"[eos] unpacking {archive} -> {EOS_DIR}")
    if EOS_DIR.exists():
        shutil.rmtree(EOS_DIR)
    (EOS_DIR / "Include").mkdir(parents=True, exist_ok=True)
    (EOS_DIR / "Bin").mkdir(parents=True, exist_ok=True)

    wanted_bins = {"EOSSDK-Win64-Shipping.dll", "libEOSSDK-Linux-Shipping.so"}
    inc_count = 0
    bin_count = 0

    with zipfile.ZipFile(archive, "r") as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            parts = Path(info.filename).parts
            lower_parts = [p.lower() for p in parts]
            if "include" in lower_parts and info.filename.lower().endswith((".h", ".inl")):
                idx = lower_parts.index("include")
                rel = Path(*parts[idx + 1:])
                dest = EOS_DIR / "Include" / rel
                dest.parent.mkdir(parents=True, exist_ok=True)
                with zf.open(info, "r") as src, open(dest, "wb") as dst:
                    shutil.copyfileobj(src, dst)
                inc_count += 1
            elif parts[-1] in wanted_bins:
                dest = EOS_DIR / "Bin" / parts[-1]
                with zf.open(info, "r") as src, open(dest, "wb") as dst:
                    shutil.copyfileobj(src, dst)
                bin_count += 1

    if not (EOS_DIR / "Include" / "eos_sdk.h").is_file():
        raise SystemExit("[eos] error: eos_sdk.h not found in archive — make sure you downloaded the EOS C SDK zip.")
    if bin_count == 0:
        raise SystemExit("[eos] error: EOSSDK-Win64-Shipping.dll / libEOSSDK-Linux-Shipping.so not found in archive.")
    print(f"[eos] extracted {inc_count} header(s) and {bin_count} shared library(ies) into thirdparty/eos/")


def write_credentials(product_id: str, sandbox_id: str, deployment_id: str,
                      client_id: str, client_secret: str, bake: bool) -> None:
    toml_path = ROOT / "config" / "eos.toml"
    toml_path.write_text(
        "# Local Epic Online Services credentials (gitignored; copied to dist/eos.toml by make_dist.py)\n"
        "[eos]\n"
        f'product_id = "{product_id}"\n'
        f'sandbox_id = "{sandbox_id}"\n'
        f'deployment_id = "{deployment_id}"\n'
        f'client_id = "{client_id}"\n'
        f'client_secret = "{client_secret}"\n'
        'relay_control = "allow"\n',
        encoding="utf-8",
    )
    print(f"[eos] wrote {toml_path}")

    if bake:
        hdr_path = ROOT / "config" / "eos_local.h"
        hdr_path.write_text(
            "#pragma once\n"
            "// Local baked EOS credentials (gitignored) so CrashRecomp.exe works zero-config without eos.toml.\n"
            f'#define CRASH_EOS_DEFAULT_PRODUCT_ID "{product_id}"\n'
            f'#define CRASH_EOS_DEFAULT_SANDBOX_ID "{sandbox_id}"\n'
            f'#define CRASH_EOS_DEFAULT_DEPLOYMENT_ID "{deployment_id}"\n'
            f'#define CRASH_EOS_DEFAULT_CLIENT_ID "{client_id}"\n'
            f'#define CRASH_EOS_DEFAULT_CLIENT_SECRET "{client_secret}"\n',
            encoding="utf-8",
        )
        print(f"[eos] wrote {hdr_path} (baked into CrashRecomp.exe on next cmake configure + build)")


def main() -> int:
    parser = argparse.ArgumentParser(description="Configure Epic Online Services (EOS) C SDK for CrashRecomp.")
    parser.add_argument("--sdk", default="", help="Path to EOS-SDK-C-*.zip, or 'auto' to search Downloads")
    parser.add_argument("--product-id", default="")
    parser.add_argument("--sandbox-id", default="")
    parser.add_argument("--deployment-id", default="")
    parser.add_argument("--client-id", default="")
    parser.add_argument("--client-secret", default="")
    parser.add_argument("--bake", action="store_true", help="Also write config/eos_local.h to bake credentials into CrashRecomp.exe")
    args = parser.parse_args()

    if args.sdk:
        archive = find_sdk_zip(args.sdk)
        if not archive:
            raise SystemExit(f"[eos] could not find EOS SDK zip ({args.sdk})")
        unpack_sdk(archive)

    creds = [args.product_id, args.sandbox_id, args.deployment_id, args.client_id, args.client_secret]
    if any(creds):
        if not all(creds):
            raise SystemExit("[eos] please pass all 5 credentials: --product-id --sandbox-id --deployment-id --client-id --client-secret")
        write_credentials(*creds, bake=args.bake)

    if not args.sdk and not any(creds):
        parser.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
