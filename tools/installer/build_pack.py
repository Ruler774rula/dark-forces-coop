"""Build the Dark Forces Remaster Co-op setup program and the full .zip pack."""

from __future__ import annotations

import argparse
import hashlib
import shutil
import struct
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
INSTALLER_DIR = Path(__file__).resolve().parent
DEFAULT_GAME_DIR = Path(r"E:\SteamLibrary\steamapps\common\STAR WARS Dark Forces Remaster")
DIST_DIR = ROOT / "dist"
PACK_NAME = "DarkForcesCoop_Full_Pack"
EXE_NAME = "DarkForcesCoop_Setup.exe"
UNINSTALLER_NAME = "df_coop_uninstall.exe"
GUIDE_NAME = "INSTALL.txt"

MOD_FILES = ("dxgi.dll", "df_coop.dll")
MAP_FILES = ("DTHSTAR.gob", "HOTHBASE.gob")
MAP_SOURCES = {
    "DTHSTAR.gob": ROOT / "build" / "deathstar" / "out" / "DTHSTAR.gob",
    "HOTHBASE.gob": ROOT / "build" / "hoth" / "out" / "HOTHBASE.gob",
}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest().upper()


def generate_icon(ico_path: Path) -> None:
    """Create a crisp 32x32 + 48x48 + 64x64 RGBA ICO matching assets/icon.svg (crimson badge with white DF)."""
    # Simple bitmap 5x7 font for 'D' and 'F'
    glyphs = {
        "D": [
            "11110",
            "10001",
            "10001",
            "10001",
            "10001",
            "10001",
            "11110",
        ],
        "F": [
            "11111",
            "10000",
            "10000",
            "11110",
            "10000",
            "10000",
            "10000",
        ],
    }

    def render_bgra(size: int) -> bytes:
        buf = bytearray(size * size * 4)
        radius = size * 0.22
        bg_r, bg_g, bg_b = 220, 38, 38
        border_r, border_g, border_b = 153, 27, 27

        def set_px(x: int, y: int, r: int, g: int, b: int, a: int) -> None:
            # DIB in ICO is bottom-up
            row = size - 1 - y
            idx = (row * size + x) * 4
            buf[idx] = b
            buf[idx + 1] = g
            buf[idx + 2] = r
            buf[idx + 3] = a

        for y in range(size):
            for x in range(size):
                # Signed distance to rounded rect [1, size-2]
                cx = max(radius + 1, min(size - 2 - radius, float(x)))
                cy = max(radius + 1, min(size - 2 - radius, float(y)))
                dx = x - cx
                dy = y - cy
                dist = (dx * dx + dy * dy) ** 0.5
                if dist <= radius - 1.2:
                    set_px(x, y, bg_r, bg_g, bg_b, 255)
                elif dist <= radius:
                    set_px(x, y, border_r, border_g, border_b, 255)
                elif dist <= radius + 0.8:
                    alpha = int(max(0.0, min(1.0, radius + 0.8 - dist)) * 255)
                    set_px(x, y, border_r, border_g, border_b, alpha)

        # Draw crisp centered "DF"
        scale = max(2, size // 16)
        glyph_w = 5 * scale
        glyph_h = 7 * scale
        gap = scale
        total_w = glyph_w * 2 + gap
        start_x = (size - total_w) // 2
        start_y = (size - glyph_h) // 2

        for idx_ch, ch in enumerate(("D", "F")):
            ox = start_x + idx_ch * (glyph_w + gap)
            rows = glyphs[ch]
            for gy, row in enumerate(rows):
                for gx, bit in enumerate(row):
                    if bit != "1":
                        continue
                    for sy in range(scale):
                        for sx in range(scale):
                            set_px(ox + gx * scale + sx, start_y + gy * scale + sy, 255, 255, 255, 255)

        return bytes(buf)

    sizes = (32, 48, 64)
    images: list[tuple[int, bytes]] = []
    for sz in sizes:
        pixels = render_bgra(sz)
        mask_stride = ((sz + 31) // 32) * 4
        and_mask = b"\x00" * (mask_stride * sz)
        header = struct.pack(
            "<IIIHHIIIIII",
            40,          # biSize
            sz,          # biWidth
            sz * 2,      # biHeight (XOR + AND)
            1,           # biPlanes
            32,          # biBitCount
            0,           # biCompression (BI_RGB)
            len(pixels) + len(and_mask),
            0, 0, 0, 0,
        )
        images.append((sz, header + pixels + and_mask))

    ico_header = struct.pack("<HHH", 0, 1, len(images))
    dir_entries = bytearray()
    offset = 6 + 16 * len(images)
    payload = bytearray()
    for sz, blob in images:
        dim = 0 if sz >= 256 else sz
        dir_entries += struct.pack("<BBBBHHII", dim, dim, 0, 0, 1, 32, len(blob), offset)
        payload += blob
        offset += len(blob)

    ico_path.write_bytes(ico_header + bytes(dir_entries) + bytes(payload))


def compress_lzms(data: bytes) -> bytes:
    """Compress raw bytes using Windows native cabinet.dll LZMS compressor."""
    import ctypes

    cab = ctypes.windll.cabinet
    cab.CreateCompressor.argtypes = [ctypes.c_uint32, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
    cab.CreateCompressor.restype = ctypes.c_int
    cab.Compress.argtypes = [
        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
        ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t),
    ]
    cab.Compress.restype = ctypes.c_int
    cab.CloseCompressor.argtypes = [ctypes.c_void_p]
    cab.CloseCompressor.restype = ctypes.c_int

    COMPRESS_ALGORITHM_LZMS = 5
    handle = ctypes.c_void_p()
    if not cab.CreateCompressor(COMPRESS_ALGORITHM_LZMS, None, ctypes.byref(handle)):
        raise OSError("CreateCompressor(LZMS) failed")
    try:
        needed = ctypes.c_size_t(0)
        cab.Compress(handle, data, len(data), None, 0, ctypes.byref(needed))
        buf = (ctypes.c_ubyte * needed.value)()
        written = ctypes.c_size_t(0)
        if not cab.Compress(handle, data, len(data), buf, needed.value, ctypes.byref(written)):
            raise OSError("Compress(LZMS) failed")
        return bytes(buf[:written.value])
    finally:
        cab.CloseCompressor(handle)


def build_embedded_dfpk(pack_dir: Path, uninstaller: Path) -> bytes:
    """Pack the uninstaller, mod and maps into a single LZMS-compressed DFPK blob."""
    files: list[tuple[str, Path]] = [(f"uninstall/{UNINSTALLER_NAME}", uninstaller)]
    for folder in ("mod_coop", "df_maps"):
        for file in sorted((pack_dir / folder).rglob("*")):
            if file.is_file():
                files.append((file.relative_to(pack_dir).as_posix(), file))

    out = bytearray()
    out += b"DFPK"
    out += struct.pack("<II", 1, len(files))
    total_raw = 0
    total_comp = 0
    for rel, path in files:
        raw = path.read_bytes()
        comp = compress_lzms(raw)
        total_raw += len(raw)
        total_comp += len(comp)
        rel_bytes = rel.encode("utf-8")
        out += struct.pack("<H", len(rel_bytes))
        out += rel_bytes
        out += struct.pack("<II", len(raw), len(comp))
        out += comp
    print(f"Embedded DFPK: {len(files)} files, {total_raw:,} B -> {total_comp:,} B ({100.0 * total_comp / total_raw:.1f}%)")
    return bytes(out)


def embed_resources_win32(exe_path: Path, manifest_path: Path | None, dfpk_blob: bytes | None) -> None:
    """Embed RT_MANIFEST (type 24, id 1) and/or the DFPK payload (RT_RCDATA, id 101)."""
    import ctypes

    kernel32 = ctypes.windll.kernel32
    kernel32.BeginUpdateResourceW.argtypes = [ctypes.c_wchar_p, ctypes.c_int]
    kernel32.BeginUpdateResourceW.restype = ctypes.c_void_p
    kernel32.UpdateResourceW.argtypes = [
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_uint16,
        ctypes.c_void_p,
        ctypes.c_uint32,
    ]
    kernel32.UpdateResourceW.restype = ctypes.c_int
    kernel32.EndUpdateResourceW.argtypes = [ctypes.c_void_p, ctypes.c_int]
    kernel32.EndUpdateResourceW.restype = ctypes.c_int

    handle = kernel32.BeginUpdateResourceW(str(exe_path), 0)
    if not handle:
        raise OSError(f"BeginUpdateResourceW failed for {exe_path}")
    try:
        if manifest_path is not None:
            # Remove default-manifest.o's en-US entry and write our manifest at language 0.
            manifest_data = manifest_path.read_bytes()
            rt_manifest = ctypes.c_void_p(24)
            res_id_1 = ctypes.c_void_p(1)
            kernel32.UpdateResourceW(handle, rt_manifest, res_id_1, 0x0409, None, 0)
            if not kernel32.UpdateResourceW(handle, rt_manifest, res_id_1, 0, manifest_data, len(manifest_data)):
                raise OSError("UpdateResourceW failed while embedding installer.manifest")

        if dfpk_blob is not None:
            rt_rcdata = ctypes.c_void_p(10)
            res_id_pack = ctypes.c_void_p(101)
            if not kernel32.UpdateResourceW(handle, rt_rcdata, res_id_pack, 0, dfpk_blob, len(dfpk_blob)):
                raise OSError("UpdateResourceW failed while embedding DFPK payload")
    finally:
        if not kernel32.EndUpdateResourceW(handle, 0):
            raise OSError("EndUpdateResourceW failed")


def compile_setup(output_exe: Path) -> None:
    """Compile the setup program. Until a payload is embedded, it works as the uninstaller."""
    build_dir = ROOT / "build"
    ico_path = build_dir / "installer.ico"
    res_obj = build_dir / "installer_res.o"
    generate_icon(ico_path)
    cache = (build_dir / "CMakeCache.txt").read_text(encoding="utf-8")
    version = next(line.split("=")[1] for line in cache.splitlines()
                   if line.startswith("CMAKE_PROJECT_VERSION:STATIC="))
    major, minor, patch = map(int, version.split("."))

    windres_cmd = [
        "windres",
        f"-DDF_MAJOR={major}", f"-DDF_MINOR={minor}", f"-DDF_PATCH={patch}",
        "-i", str(INSTALLER_DIR / "installer.rc"),
        "-o", str(res_obj),
        "-I", str(INSTALLER_DIR),
        "-I", str(build_dir),
    ]
    print("Running:", " ".join(windres_cmd))
    subprocess.run(windres_cmd, check=True)

    output_exe.parent.mkdir(parents=True, exist_ok=True)
    gxx_cmd = [
        "g++",
        "-std=c++20",
        f"-DDF_VERSION_CODE={major * 10000 + minor * 100 + patch}",
        "-DNOMINMAX", "-DUNICODE", "-D_UNICODE",
        "-O2",
        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
        "-Wall",
        "-Wextra",
        "-finput-charset=UTF-8",
        "-mwindows",
        "-municode",
        "-static",
        "-static-libstdc++",
        "-static-libgcc",
        str(INSTALLER_DIR / "main.cpp"),
        str(INSTALLER_DIR / "installer_core.cpp"),
        "-I", str(ROOT / "src"),
        str(build_dir / "libdf_coop_core.a"),
        "-lws2_32",
        str(res_obj),
        "-o", str(output_exe),
        "-lcomctl32",
        "-lole32",
        "-lshell32",
        "-luuid",
        "-ladvapi32",
        "-lgdi32",
        "-luser32",
    ]
    print("Running:", " ".join(gxx_cmd))
    subprocess.run(gxx_cmd, check=True)

    subprocess.run(["strip", "--strip-all", str(output_exe)], check=True)
    embed_resources_win32(output_exe, INSTALLER_DIR / "installer.manifest", None)


def populate_from_zip(src_zip: Path, pack_dir: Path) -> None:
    """Extract the custom maps from an existing verified pack .zip."""
    print(f"Using verified map payload from existing archive: {src_zip}")
    with zipfile.ZipFile(src_zip, "r") as zf:
        for info in zf.infolist():
            parts = Path(info.filename).parts
            if info.is_dir() or len(parts) < 2:
                continue
            folder = parts[0]
            if folder == "df_maps" and parts[1:] in {(gob,) for gob in MAP_FILES}:
                dst = pack_dir.joinpath(folder, *parts[1:])
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(zf.read(info))


def report_contents(pack_dir: Path) -> None:
    for gob in MAP_FILES:
        path = pack_dir / "df_maps" / gob
        if not path.is_file():
            raise FileNotFoundError(f"Missing map file: {gob}")
        print(f"Map:  {gob:<16} {path.stat().st_size:>10,} B  SHA256={sha256_file(path)[:16]}")


def create_pack(game_dir: Path, from_zip: Path | None = None) -> Path:
    pack_dir = DIST_DIR / PACK_NAME
    zip_path = DIST_DIR / f"{PACK_NAME}.zip"

    subprocess.run(["cmake", "--build", str(ROOT / "build"), "--target", "df_coop", "dxgi"], check=True)

    # Decide map source BEFORE wiping pack_dir.
    use_zip: Path | None = from_zip
    if use_zip is None:
        local_maps_ready = all(
            MAP_SOURCES[gob].is_file() or (game_dir / "df_maps" / gob).is_file()
            for gob in MAP_FILES
        )
        if not local_maps_ready and zip_path.is_file():
            use_zip = zip_path

    if pack_dir.exists():
        shutil.rmtree(pack_dir)
    pack_dir.mkdir(parents=True, exist_ok=True)

    if use_zip is not None:
        populate_from_zip(use_zip, pack_dir)
    else:
        (pack_dir / "df_maps").mkdir()
        for gob in MAP_FILES:
            src = MAP_SOURCES[gob] if MAP_SOURCES[gob].is_file() else (game_dir / "df_maps" / gob)
            shutil.copy2(src, pack_dir / "df_maps" / gob)
    report_contents(pack_dir)

    # Always ship the current local build, even when reusing an older asset archive.
    (pack_dir / "mod_coop").mkdir()
    for dll in MOD_FILES:
        shutil.copy2(ROOT / "build" / dll, pack_dir / "mod_coop" / dll)
    shutil.copy2(ROOT / GUIDE_NAME, pack_dir / GUIDE_NAME)

    # The uninstaller is the setup program without a payload.
    uninstaller = ROOT / "build" / UNINSTALLER_NAME
    compile_setup(uninstaller)
    exe_path = DIST_DIR / EXE_NAME
    shutil.copy2(uninstaller, exe_path)
    embed_resources_win32(exe_path, None, build_embedded_dfpk(pack_dir, uninstaller))

    # The .zip holds the setup program and the same files for a manual installation.
    tmp_zip = DIST_DIR / f"{PACK_NAME}.zip.tmp"
    with zipfile.ZipFile(tmp_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for file in sorted(pack_dir.rglob("*")):
            if file.is_file():
                arcname = file.relative_to(pack_dir).as_posix()
                zf.write(file, arcname)
        zf.write(exe_path, EXE_NAME, compress_type=zipfile.ZIP_STORED)
    tmp_zip.replace(zip_path)

    print(f"\nSetup EXE: {exe_path} ({exe_path.stat().st_size / (1024 * 1024):.2f} MiB)")
    print(f"Full ZIP:  {zip_path} ({zip_path.stat().st_size / (1024 * 1024):.2f} MiB)")
    return zip_path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game-dir", type=Path, default=DEFAULT_GAME_DIR)
    parser.add_argument("--from-zip", type=Path, default=None)
    args = parser.parse_args()
    create_pack(args.game_dir, from_zip=args.from_zip)
    return 0


if __name__ == "__main__":
    sys.exit(main())
