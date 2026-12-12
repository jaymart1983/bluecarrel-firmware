#!/usr/bin/env bash
# Publish one or more signed firmware builds to an update page for the Bluecarrel app.
#
# Single-board (legacy, X4 Pro):
#   FIRMWARE_SIGNING_KEY_FILE=key.pem scripts/make_firmware_json.sh <update-page-dir> [firmware.bin]
#
# Multi-board:
#   FIRMWARE_SIGNING_KEY_FILE=key.pem scripts/make_firmware_json.sh <update-page-dir> \
#     --board x4pro:.pio/build/x4pro-gh_release/firmware.bin[:full.bin] \
#     --board x4c:.pio/build/x4c-bc_release/firmware.bin[:full.bin] \
#     ...
#
# Writes into <dir>:
#   bluecarrel-<board>-<stamp>.bin         app image (Bluetooth updates, or USB at 0x10000)
#   bluecarrel-<board>-<stamp>.bin.sig     its signature as hex text (for /firmware/firmware.bin.sig)
#   bluecarrel-<board>-<stamp>-full.bin    merged USB flash image (when supplied or already in <dir>)
#   firmware.json                          top-level x4pro fields (backward-compatible) + "boards" map
#
# Signature (docs/security-v2.md): ECDSA P-256 with SHA-256 over the ASCII bytes
# "X4FW1|<stamp>|<sha256 lowercase hex>" (no newline), DER encoded, lowercase hex.
# The key must match src/network/FirmwareSigningKey.h. Without FIRMWARE_SIGNING_KEY_FILE
# the script refuses unless ALLOW_UNSIGNED=1; readers refuse unsigned images.
set -euo pipefail

dir=${1:?usage: $0 <update-page-dir> [firmware.bin | --board <id>:<bin>[:<full.bin>] ...]}
shift

header=src/network/BuildStamp.h
key_header=src/network/FirmwareSigningKey.h

stamp=$(sed -n 's/.*X4_BUILD_STAMP "\([0-9.]*\)".*/\1/p' "$header")
[ -n "$stamp" ] || { echo "no X4_BUILD_STAMP in $header" >&2; exit 1; }
[[ "$stamp" =~ ^[0-9]{8}\.[0-9]{4}$ ]] || { echo "X4_BUILD_STAMP '$stamp' is not yyyyMMdd.HHmm" >&2; exit 1; }

declare -a BOARD_SPECS=()
if [ "$#" -eq 0 ]; then
  BOARD_SPECS+=("x4pro:.pio/build/x4pro/firmware.bin")
elif [ "$1" != "--board" ]; then
  BOARD_SPECS+=("x4pro:$1")
  shift
fi

while [ "$#" -gt 0 ]; do
  case "$1" in
    --board)
      shift
      [ "$#" -gt 0 ] || { echo "--board requires <id>:<firmware.bin>[:<full.bin>]" >&2; exit 1; }
      BOARD_SPECS+=("$1")
      shift
      ;;
    *)
      echo "unexpected argument: $1" >&2
      exit 1
      ;;
  esac
done

[ "${#BOARD_SPECS[@]}" -gt 0 ] || { echo "no boards specified" >&2; exit 1; }

# Lowercase hex of stdin, no separators (od is on both macOS and Linux).
to_hex() { od -An -v -tx1 | tr -d ' \n'; }

sha256_file() {
  local f=$1
  local h
  if command -v sha256sum >/dev/null; then
    h=$(sha256sum "$f" | cut -d' ' -f1)
  else
    h=$(shasum -a 256 "$f" | cut -d' ' -f1)
  fi
  printf '%s' "$h" | tr 'A-F' 'a-f'
}

work=$(mktemp -d "${TMPDIR:-/tmp}/x4fw.XXXXXX")
trap 'rm -rf "$work"' EXIT

signing_enabled=0
if [ -n "${FIRMWARE_SIGNING_KEY_FILE:-}" ]; then
  [ -r "$FIRMWARE_SIGNING_KEY_FILE" ] || { echo "cannot read FIRMWARE_SIGNING_KEY_FILE ($FIRMWARE_SIGNING_KEY_FILE)" >&2; exit 1; }
  openssl pkey -in "$FIRMWARE_SIGNING_KEY_FILE" -pubout -out "$work/public.pem"
  public_hex=$(openssl pkey -pubin -in "$work/public.pem" -outform DER | to_hex)
  firmware_hex=$(grep -o '0x[0-9a-fA-F][0-9a-fA-F]' "$key_header" | sed 's/^0x//' | tr -d '\n' | tr 'A-F' 'a-f')
  if [ "$public_hex" != "$firmware_hex" ]; then
    echo "signing key does not match $key_header; readers would refuse this image" >&2
    exit 1
  fi
  signing_enabled=1
elif [ "${ALLOW_UNSIGNED:-}" = "1" ]; then
  echo "warning: ALLOW_UNSIGNED=1, publishing unsigned image(s); readers will refuse to install them" >&2
else
  echo "FIRMWARE_SIGNING_KEY_FILE is not set; refusing to publish unsigned images (set ALLOW_UNSIGNED=1 to override)" >&2
  exit 1
fi

mkdir -p "$dir"
records_tsv="$work/records.tsv"
: > "$records_tsv"

for spec in "${BOARD_SPECS[@]}"; do
  IFS=':' read -r board_id bin_path full_src <<< "$spec"
  [ -n "$board_id" ] || { echo "empty board id in '$spec'" >&2; exit 1; }
  [ -f "$bin_path" ] || { echo "no firmware image at $bin_path for board $board_id" >&2; exit 1; }

  sha=$(sha256_file "$bin_path")
  size=$(wc -c < "$bin_path" | tr -d ' ')
  file="bluecarrel-${board_id}-${stamp}.bin"
  full_file=""

  cp "$bin_path" "$dir/$file"
  chmod 644 "$dir/$file"

  if [ -n "${full_src:-}" ]; then
    [ -f "$full_src" ] || { echo "no full image at $full_src for board $board_id" >&2; exit 1; }
    full_file="bluecarrel-${board_id}-${stamp}-full.bin"
    if [ "$(cd "$(dirname "$full_src")" && pwd)/$(basename "$full_src")" != "$(cd "$dir" && pwd)/$full_file" ]; then
      cp "$full_src" "$dir/$full_file"
    fi
    chmod 644 "$dir/$full_file"
  elif [ -f "$dir/bluecarrel-${board_id}-${stamp}-full.bin" ]; then
    full_file="bluecarrel-${board_id}-${stamp}-full.bin"
  fi

  signature=""
  if [ "$signing_enabled" = "1" ]; then
    printf '%s' "X4FW1|$stamp|$sha" > "$work/message"
    openssl dgst -sha256 -sign "$FIRMWARE_SIGNING_KEY_FILE" -out "$work/signature.der" "$work/message"
    if ! openssl dgst -sha256 -verify "$work/public.pem" -signature "$work/signature.der" "$work/message" >/dev/null; then
      echo "signature for $board_id does not verify with the signing key's public key" >&2
      exit 1
    fi
    signature=$(to_hex < "$work/signature.der")
    if [ -z "$signature" ] || [ "${#signature}" -gt 256 ]; then
      echo "unexpected signature length ${#signature} for $board_id" >&2
      exit 1
    fi
    printf '%s\n' "$signature" > "$dir/$file.sig.tmp"
    chmod 644 "$dir/$file.sig.tmp"
    mv "$dir/$file.sig.tmp" "$dir/$file.sig"
  else
    rm -f "$dir/$file.sig"
  fi

  printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$board_id" "$file" "$full_file" "$size" "$sha" "$signature" >> "$records_tsv"
done

python3 - "$stamp" "$records_tsv" "$dir/firmware.json.tmp" <<'EOF'
import json, sys

stamp, records_path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]

BOARD_META = {
    "x4pro":     {"label": "Xteink X4 Pro",              "mcu": "esp32s3", "screen_width": 480, "screen_height": 800},
    "x4c":       {"label": "Xteink X4 Classic",          "mcu": "esp32s3", "screen_width": 480, "screen_height": 800},
    "papermono": {"label": "M5Stack Paper Mono",         "mcu": "esp32s3", "screen_width": 480, "screen_height": 800},
    "sticky":    {"label": "Seeed Sticky",               "mcu": "esp32s3", "screen_width": 480, "screen_height": 800},
    "papers3":   {"label": "M5Stack PaperS3",            "mcu": "esp32s3", "screen_width": 540, "screen_height": 960},
    "lilygo":    {"label": "LilyGo T5 S3 4.7\"",         "mcu": "esp32s3", "screen_width": 540, "screen_height": 960},
    "eego_a4":   {"label": "EEGO Reader A4",             "mcu": "esp32s3", "screen_width": 552, "screen_height": 768},
    "murphy_m4": {"label": "Murphy M4",                  "mcu": "esp32s3", "screen_width": 480, "screen_height": 800},
    "x4_x3":     {"label": "Xteink X4 / X3 (ESP32-C3)",  "mcu": "esp32c3", "aliases": ["x4", "x3"], "screen_width": 480, "screen_height": 800},
}

boards = {}
order = []
with open(records_path, "r", encoding="utf-8") as fh:
    for line in fh:
        line = line.rstrip("\n")
        if not line:
            continue
        board_id, filename, full_file, size_s, sha, sig = line.split("\t")
        meta = BOARD_META.get(board_id, {"label": board_id, "mcu": "esp32s3", "screen_width": 480, "screen_height": 800})
        entry = {
            "label": meta["label"],
            "mcu": meta["mcu"],
        }
        if "aliases" in meta:
            entry["aliases"] = meta["aliases"]
        entry["screen_width"] = meta["screen_width"]
        entry["screen_height"] = meta["screen_height"]
        entry["file"] = filename
        if full_file:
            entry["full_file"] = full_file
        entry["size"] = int(size_s)
        entry["sha256"] = sha
        if sig:
            entry["signature"] = sig
        boards[board_id] = entry
        order.append(board_id)

primary_id = "x4pro" if "x4pro" in boards else order[0]
primary = boards[primary_id]

manifest = {
    "version": stamp,
    "file": primary["file"],
    "size": primary["size"],
    "sha256": primary["sha256"],
}
if "signature" in primary:
    manifest["signature"] = primary["signature"]
manifest["boards"] = boards

with open(out_path, "w", encoding="utf-8") as out:
    json.dump(manifest, out, separators=(",", ":"))
    out.write("\n")
EOF

chmod 644 "$dir/firmware.json.tmp"
# Write the manifest last and atomically: the app must never see a manifest that
# names an image that is not fully there yet.
mv "$dir/firmware.json.tmp" "$dir/firmware.json"
cat "$dir/firmware.json"
