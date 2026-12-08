#!/usr/bin/env bash
set -euo pipefail

UBOOT=$(cd -- "$(dirname -- "$0")" && pwd)
DISTRO=$(dirname -- "$UBOOT")
OUT=${OUT:-$DISTRO/workspace/build/uboot}
IMG=${IMG:-$DISTRO/build/boot.img}
BASE=${BASE_BOOT_IMG:-$DISTRO/boot/base/boot.img}
if [[ -z ${BASE_BOOT_IMG:-} && ! -f $BASE ]]; then
    BASE=$DISTRO/workspace/ref/k50-boot/base/boot.img
fi
if [[ ! -r $BASE ]]; then
    printf 'Cannot read base boot image %s. Set BASE_BOOT_IMG to a K50 boot image.\n' "$BASE" >&2
    exit 1
fi

case "$(uname -m)" in
    aarch64|arm64) default_cross= ;;
    *) default_cross=aarch64-linux-gnu- ;;
esac
CROSS=${CROSS_COMPILE-$default_cross}
JOBS=${JOBS:-$(nproc)}

mkdir -p -- "$OUT" "$(dirname -- "$IMG")"
OUT=$(cd -- "$OUT" && pwd)
make_args=(-C "$UBOOT" O="$OUT" CROSS_COMPILE="$CROSS")

printf '\n== Rubens U-Boot configuration ==\n'
make "${make_args[@]}" rubens_defconfig

# Use U-Boot's regular .env preprocessor on a generated copy of the board env.
bootargs=$(cat "$DISTRO/boot/bootargs")
awk -v args="$bootargs" '/^rubens_bootargs=/ { print "bootargs=" args; print "rubens_bootargs=" args; next } { print }' \
    "$UBOOT/board/xiaomi/rubens/rubens.env" > "$OUT/rubens.env"

printf '\n== Build AArch64 U-Boot ==\n'
make "${make_args[@]}" -j"$JOBS" ENV_FILE="$OUT/rubens.env" u-boot-nodtb.bin

printf '\n== Pack MTK boot image (Option B) ==\n'
python3 - "$BASE" "$OUT/base-trailing.dtb" <<'PY'
import struct, sys, zlib
with open(sys.argv[1], 'rb') as f:
    hdr = f.read(1648)
    ksize = struct.unpack_from('<I', hdr, 8)[0]
    f.seek(4096)
    kdata = f.read(ksize)
d = zlib.decompressobj(16 + zlib.MAX_WBITS)
d.decompress(kdata)
dtb = d.unused_data
if dtb[:4] != b'\xd0\x0d\xfe\xed':
    raise SystemExit(f'Missing trailing DTB in {sys.argv[1]}: {dtb[:4]!r}')
with open(sys.argv[2], 'wb') as out:
    out.write(dtb)
PY
gzip -n -c "$OUT/u-boot-nodtb.bin" > "$OUT/u-boot-nodtb.bin.gz"
cat "$OUT/u-boot-nodtb.bin.gz" "$OUT/base-trailing.dtb" \
    > "$OUT/uboot-payload"

pack_dir=$(mktemp -d -- "$(dirname -- "$IMG")/.rubens-pack.XXXXXX")
trap 'rm -rf -- "$pack_dir"' EXIT
python3 "$DISTRO/boot/k50-pack-boot.py" --base "$BASE" --image "$OUT/uboot-payload" \
    --gzip-dtb --out "$pack_dir/boot.img"
mv -fT -- "$pack_dir/boot.img" "$IMG"
stat -c '%n: %s bytes' -- "$OUT/uboot-payload" "$IMG"
printf 'UBOOT-RUBENS-DONE\n'
