#!/usr/bin/env python3
"""
prepare_dust_data.py - Asset & binary preparation tool for Dust: An Elysian Tail (PS Vita)

Extracts the unencrypted ARMv7 Mach-O slice, Mono AOT assemblies/aotdata,
game Content/, packs Content/voice/ (1,675 files) into 4 KB-aligned voice.pak,
and transcodes MP4 cutscenes to 960x544 H.264 Main@L3.1 + AAC 44.1 kHz for SceAvPlayer.

voice.pak binary layout (Little-Endian, 4096-byte aligned payloads):
  Header (16 bytes):
    char     magic[8]    = "DUSTVPK1"
    uint32_t version     = 1
    uint32_t file_count  = N
  Index (N * 16 bytes, sorted lexicographically by lowercase relative path):
    uint32_t name_off    = byte offset into string table from file start
    uint32_t name_len    = byte length of UTF-8 path (excluding NUL)
    uint32_t data_off    = 4096-byte aligned payload offset from file start
    uint32_t data_size   = uncompressed payload size in bytes
  String table: NUL-terminated UTF-8 paths relative to Content/ (e.g. "voice/avgustin_000_000.xnb")
  Payloads: each padded to a 4096-byte boundary
"""

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

DEFAULT_OUT = "./dust_data"
DEFAULT_FFMPEG = shutil.which("ffmpeg") or "ffmpeg"

APP_PREFIX = "Payload/DAET_iOS.app/"
NON_EN_VIDEO_RE = re.compile(r"_(de|es|fr|it|ja)\.(mp4|xnb)$", re.IGNORECASE)

CPU_TYPE_ARM = 12
FAT_MAGIC = 0xCAFEBABE
MH_MAGIC = 0xFEEDFACE
ALIGN = 4096


def align_up(val: int, alignment: int = ALIGN) -> int:
    return (val + alignment - 1) & ~(alignment - 1)


def extract_armv7_slice(fat_bytes: bytes) -> bytes:
    """Pure-Python Mach-O fat binary slicer for CPU_TYPE_ARM (armv7)."""
    if len(fat_bytes) < 8:
        raise ValueError("Binary too small to be a Mach-O file")
    magic_be, nfat = struct.unpack(">II", fat_bytes[:8])
    if magic_be == FAT_MAGIC:
        for i in range(nfat):
            off_hdr = 8 + i * 20
            cputype, cpusub, offset, size, _align = struct.unpack(
                ">IIIII", fat_bytes[off_hdr : off_hdr + 20]
            )
            if cputype == CPU_TYPE_ARM:
                slice_bytes = fat_bytes[offset : offset + size]
                magic_le = struct.unpack("<I", slice_bytes[:4])[0]
                if magic_le != MH_MAGIC:
                    raise ValueError(f"Unexpected thin Mach-O magic: 0x{magic_le:08x}")
                return slice_bytes
        raise ValueError("No CPU_TYPE_ARM (12) slice found in fat Mach-O")
    magic_le = struct.unpack("<I", fat_bytes[:4])[0]
    if magic_le == MH_MAGIC:
        return fat_bytes
    raise ValueError(f"Unrecognized Mach-O magic: 0x{magic_be:08x}")


def write_voice_pak(z: zipfile.ZipFile, voice_entries: list[str], pak_path: Path) -> tuple[int, int]:
    """Pack Content/voice/* into a 4 KB-aligned uncompressed voice.pak archive."""
    items = []
    for member in voice_entries:
        rel = member[len(APP_PREFIX + "Content/") :]
        items.append((rel.lower(), rel, member))
    items.sort(key=lambda x: x[0])

    count = len(items)
    header_size = 16
    index_size = count * 16

    str_table = bytearray()
    name_meta = []
    for _key, rel, _member in items:
        enc = rel.encode("utf-8")
        name_off = header_size + index_size + len(str_table)
        str_table.extend(enc)
        str_table.append(0)
        name_meta.append((name_off, len(enc)))

    data_cursor = align_up(header_size + index_size + len(str_table), ALIGN)
    index_bytes = bytearray()
    payload_plan = []
    total_payload = 0

    for idx, (_key, _rel, member) in enumerate(items):
        info = z.getinfo(member)
        sz = info.file_size
        name_off, name_len = name_meta[idx]
        index_bytes.extend(struct.pack("<4I", name_off, name_len, data_cursor, sz))
        payload_plan.append((member, data_cursor, sz))
        total_payload += sz
        data_cursor = align_up(data_cursor + sz, ALIGN)

    pak_path.parent.mkdir(parents=True, exist_ok=True)
    with open(pak_path, "wb") as f:
        f.write(b"DUSTVPK1")
        f.write(struct.pack("<2I", 1, count))
        f.write(index_bytes)
        f.write(str_table)
        for member, target_off, sz in payload_plan:
            cur = f.tell()
            if cur < target_off:
                f.write(b"\x00" * (target_off - cur))
            with z.open(member) as src:
                shutil.copyfileobj(src, f, length=1024 * 1024)
        # Pad final size to 4 KB
        cur = f.tell()
        rem = align_up(cur, ALIGN) - cur
        if rem:
            f.write(b"\x00" * rem)

    return count, total_payload


def transcode_video(ffmpeg_bin: str, src_path: Path, dst_path: Path) -> None:
    """Transcode MP4 to PS Vita SceAvPlayer-compatible 960x544 H.264 Main@L3.1 + AAC 44.1 kHz."""
    dst_path.parent.mkdir(parents=True, exist_ok=True)
    vf = "scale=960:544:force_original_aspect_ratio=decrease,pad=960:544:(ow-iw)/2:(oh-ih)/2"
    cmd = [
        ffmpeg_bin,
        "-y",
        "-hide_banner",
        "-loglevel",
        "error",
        "-i",
        str(src_path),
        "-vf",
        vf,
        "-c:v",
        "libx264",
        "-profile:v",
        "main",
        "-level:v",
        "3.1",
        "-pix_fmt",
        "yuv420p",
        "-b:v",
        "2000k",
        "-maxrate",
        "2500k",
        "-bufsize",
        "4000k",
        "-c:a",
        "aac",
        "-ar",
        "44100",
        "-ac",
        "2",
        "-b:a",
        "128k",
        "-movflags",
        "+faststart",
        str(dst_path),
    ]
    subprocess.run(cmd, check=True)


def should_extract_root_file(rel: str) -> bool:
    if rel in ("DAET_iOS.exe", "Info.plist", "OpenTK-1.0.dll.config"):
        return True
    if rel.endswith((".dll", ".aotdata.armv7")) and "/" not in rel:
        return True
    if rel.startswith(".monotouch-32/") and not rel.endswith("/"):
        return True
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description="Prepare Dust: An Elysian Tail (iOS) data for PS Vita")
    parser.add_argument("--ipa", required=True, help="Path to your legally obtained Dust: An Elysian Tail iOS .ipa file")
    parser.add_argument("--out", default=DEFAULT_OUT, help="Output directory to copy to ux0:data/dust (default: ./dust_data)")
    parser.add_argument("--ffmpeg", default=DEFAULT_FFMPEG, help="Path to ffmpeg binary (default: auto-detected from PATH)")
    parser.add_argument("--all-langs", action="store_true", help="Include non-English cutscene MP4s")
    parser.add_argument("--skip-video", action="store_true", help="Copy/skip video transcoding for fast test runs")
    parser.add_argument(
        "--sample-video",
        action="store_true",
        help="Transcode only 1 sample MP4 (chapter_1.mp4) to verify ffmpeg flags, skip the rest",
    )
    args = parser.parse_args()

    ipa_path = Path(args.ipa)
    out_dir = Path(args.out)
    if not ipa_path.is_file():
        print(f"ERROR: IPA not found: {ipa_path}", file=sys.stderr)
        return 1

    out_dir.mkdir(parents=True, exist_ok=True)
    print(f"[prepare_dust_data] IPA: {ipa_path}")
    print(f"[prepare_dust_data] Out: {out_dir}")

    voice_entries = []
    mp4_entries = []
    extracted_root = 0
    extracted_content = 0

    with zipfile.ZipFile(ipa_path, "r") as z:
        # 1. Extract and slice DAET_iOS -> DAET_iOS.armv7
        print("[1/4] Extracting ARMv7 thin Mach-O binary -> DAET_iOS.armv7 ...")
        fat_bytes = z.read(APP_PREFIX + "DAET_iOS")
        armv7_bytes = extract_armv7_slice(fat_bytes)
        bin_out = out_dir / "DAET_iOS.armv7"
        bin_out.write_bytes(armv7_bytes)
        print(f"      Wrote {bin_out.name} ({len(armv7_bytes):,} bytes)")

        # 2. Extract assemblies, aotdata.armv7, Info.plist, .monotouch-32/, and Content/
        print("[2/4] Extracting assemblies, AOT data, Info.plist, and Content/ ...")
        for member in z.namelist():
            if not member.startswith(APP_PREFIX) or member.endswith("/"):
                continue
            rel = member[len(APP_PREFIX) :]

            if should_extract_root_file(rel):
                dst = out_dir / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                with z.open(member) as src, open(dst, "wb") as out_f:
                    shutil.copyfileobj(src, out_f)
                extracted_root += 1
            elif rel.startswith("Content/voice/"):
                voice_entries.append(member)
            elif rel.startswith("Content/"):
                if rel.startswith("Content/video/"):
                    if not args.all_langs and NON_EN_VIDEO_RE.search(rel):
                        continue
                    if rel.lower().endswith(".mp4"):
                        mp4_entries.append((member, rel))
                        continue
                dst = out_dir / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                with z.open(member) as src, open(dst, "wb") as out_f:
                    shutil.copyfileobj(src, out_f)
                extracted_content += 1

        print(f"      Root/AOT files: {extracted_root}, Content files (non-voice/non-mp4): {extracted_content}")

        # 3. Pack Content/voice/ into voice.pak
        print(f"[3/4] Packing {len(voice_entries)} voice files into voice.pak (4 KB-aligned) ...")
        pak_path = out_dir / "voice.pak"
        v_count, v_payload = write_voice_pak(z, voice_entries, pak_path)
        print(
            f"      Wrote {pak_path.name}: {v_count} files, payload={v_payload/1024/1024:.2f} MB, "
            f"archive={pak_path.stat().st_size/1024/1024:.2f} MB"
        )

        # 4. Video transcoding
        mp4_entries.sort(key=lambda x: x[1])
        if args.skip_video and not args.sample_video:
            print(f"[4/4] Skipping {len(mp4_entries)} MP4 videos (--skip-video).")
        else:
            ffmpeg_bin = args.ffmpeg if Path(args.ffmpeg).is_file() else shutil.which("ffmpeg")
            if not ffmpeg_bin:
                print(f"ERROR: ffmpeg not found at {args.ffmpeg} or in PATH", file=sys.stderr)
                return 1
            targets = mp4_entries[:1] if args.sample_video else mp4_entries
            mode_note = " (sample mode: 1 file)" if args.sample_video else ""
            print(f"[4/4] Transcoding {len(targets)}/{len(mp4_entries)} MP4 videos{mode_note} with {ffmpeg_bin} ...")
            with tempfile.TemporaryDirectory(prefix="dust_vid_") as tmpdir:
                for idx, (member, rel) in enumerate(targets, 1):
                    src_tmp = Path(tmpdir) / Path(rel).name
                    dst = out_dir / rel
                    with z.open(member) as src, open(src_tmp, "wb") as out_f:
                        shutil.copyfileobj(src, out_f)
                    print(f"      [{idx}/{len(targets)}] {rel} -> 960x544 H.264 Main@L3.1 + AAC 44.1kHz ...")
                    transcode_video(ffmpeg_bin, src_tmp, dst)
                    print(f"          done ({dst.stat().st_size/1024/1024:.2f} MB)")

    print("[prepare_dust_data] Complete!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
