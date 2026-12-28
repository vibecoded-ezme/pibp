#!/usr/bin/env python3
"""Integration tests for pibp.

The test generator and verifier use only Python's standard library so the
suite runs anywhere Python 3 is available.  Optional external tools validate
the output when installed.
"""

import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

PNG_SIG = b"\x89PNG\r\n\x1a\n"
CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


def make_chunk(kind, data):
    return (struct.pack(">I", len(data)) + kind + data
            + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF))


def make_png(width, height, depth, color_type, rows, extras=(), idat_split=97):
    raw = b"".join(b"\x00" + row for row in rows)
    compressed = zlib.compress(raw, 6)
    ihdr = struct.pack(">IIBBBBB", width, height, depth, color_type, 0, 0, 0)
    out = [PNG_SIG, make_chunk(b"IHDR", ihdr)]
    out.extend(make_chunk(kind, data) for kind, data in extras)
    for start in range(0, len(compressed), idat_split):
        out.append(make_chunk(b"IDAT", compressed[start:start + idat_split]))
    out.append(make_chunk(b"IEND", b""))
    return b"".join(out)


ADAM7 = ((0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4),
         (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2))


def pass_extent(size, start, step):
    return 0 if size <= start else (size - start + step - 1) // step


def interlaced_raw(width, height, depth, color_type, rows):
    """Convert a full raster into Adam7 pass scanlines with filter 0."""
    channels = CHANNELS[color_type]
    bits = channels * depth
    pixel_bytes = bits // 8
    filtered = bytearray()
    for x0, y0, dx, dy in ADAM7:
        pw = pass_extent(width, x0, dx)
        ph = pass_extent(height, y0, dy)
        if not pw or not ph:
            continue
        pass_row_bytes = (pw * bits + 7) // 8
        for py in range(ph):
            src = rows[y0 + py * dy]
            row = bytearray(pass_row_bytes)
            for px in range(pw):
                x = x0 + px * dx
                if depth >= 8:
                    row[px * pixel_bytes:(px + 1) * pixel_bytes] = \
                        src[x * pixel_bytes:(x + 1) * pixel_bytes]
                else:
                    src_bit = x * depth
                    dst_bit = px * depth
                    value = ((src[src_bit // 8]
                              >> (8 - depth - src_bit % 8))
                             & ((1 << depth) - 1))
                    row[dst_bit // 8] |= value << (8 - depth - dst_bit % 8)
            filtered += b"\x00" + bytes(row)
    return bytes(filtered)


def make_interlaced_png(width, height, depth, color_type, rows, extras=()):
    compressed = zlib.compress(
        interlaced_raw(width, height, depth, color_type, rows), 6)
    ihdr = struct.pack(">IIBBBBB", width, height, depth, color_type, 0, 0, 1)
    out = [PNG_SIG, make_chunk(b"IHDR", ihdr)]
    out.extend(make_chunk(kind, data) for kind, data in extras)
    for start in range(0, len(compressed), 97):
        out.append(make_chunk(b"IDAT", compressed[start:start + 97]))
    out.append(make_chunk(b"IEND", b""))
    return b"".join(out)


def frame_data(rows):
    return zlib.compress(b"".join(b"\x00" + row for row in rows), 6)


def make_apng(width, height, depth, color_type, rows, frames,
              default_in_animation=True, interlace=False, split_fdat=False,
              frame_ops=None, extras=(), num_plays=0):
    """Build a small APNG.  Each frame is (rows, x, y, delay_num, delay_den)."""
    compressed = (zlib.compress(
        interlaced_raw(width, height, depth, color_type, rows), 6)
        if interlace else frame_data(rows))
    ihdr = struct.pack(">IIBBBBB", width, height, depth, color_type, 0, 0,
                       1 if interlace else 0)
    frame_count = len(frames) + (1 if default_in_animation else 0)
    out = [PNG_SIG, make_chunk(b"IHDR", ihdr)]
    out.extend(make_chunk(kind, data) for kind, data in extras)
    out.extend([make_chunk(b"acTL",
                           struct.pack(">II", frame_count, num_plays))])
    sequence = 0
    if default_in_animation:
        out.append(make_chunk(b"fcTL", struct.pack(
            ">IIIIIHHBB", sequence, width, height, 0, 0, 10, 100, 0, 0)))
        sequence += 1
    for start in range(0, len(compressed), 97):
        out.append(make_chunk(b"IDAT", compressed[start:start + 97]))
    for index, (frame_rows, x, y, delay_num, delay_den) in enumerate(frames):
        bits = CHANNELS[color_type] * depth
        frame_width = len(frame_rows[0]) * 8 // bits
        dispose, blend = frame_ops[index] if frame_ops else (0, 0)
        out.append(make_chunk(b"fcTL", struct.pack(
            ">IIIIIHHBB", sequence, frame_width, len(frame_rows),
            x, y, delay_num, delay_den, dispose, blend)))
        sequence += 1
        data = (zlib.compress(
            interlaced_raw(frame_width, len(frame_rows), depth, color_type,
                           frame_rows), 6)
            if interlace else frame_data(frame_rows))
        if split_fdat and len(data) > 1:
            middle = len(data) // 2
            parts = (data[:middle], data[middle:])
        else:
            parts = (data,)
        for part in parts:
            out.append(make_chunk(b"fdAT", struct.pack(">I", sequence) + part))
            sequence += 1
    out.append(make_chunk(b"IEND", b""))
    return b"".join(out)


def parse_chunks(data):
    if not data.startswith(PNG_SIG):
        raise AssertionError("bad PNG signature")
    chunks = []
    offset = len(PNG_SIG)
    while offset < len(data):
        if offset + 12 > len(data):
            raise AssertionError("truncated chunk")
        length = struct.unpack(">I", data[offset:offset + 4])[0]
        kind = data[offset + 4:offset + 8]
        payload = data[offset + 8:offset + 8 + length]
        crc = struct.unpack(">I", data[offset + 8 + length:offset + 12 + length])[0]
        if zlib.crc32(kind + payload) & 0xFFFFFFFF != crc:
            raise AssertionError("bad CRC for " + kind.decode("latin1"))
        chunks.append((kind, payload))
        offset += 12 + length
        if kind == b"IEND":
            break
    return chunks


def paeth(a, b, c):
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def unfilter(data, width, height, depth, color_type):
    channels = CHANNELS[color_type]
    row_bytes = (width * channels * depth + 7) // 8
    bpp = max(1, (channels * depth + 7) // 8)
    stride = row_bytes + 1
    if len(data) != stride * height:
        raise AssertionError(f"filtered size {len(data)} != {stride * height}")
    raw = bytearray(row_bytes * height)
    for y in range(height):
        src = data[y * stride:(y + 1) * stride]
        f = src[0]
        body = src[1:]
        dst = y * row_bytes
        prev = dst - row_bytes if y else None
        for x in range(row_bytes):
            left = raw[dst + x - bpp] if x >= bpp else 0
            up = raw[prev + x] if prev is not None else 0
            up_left = raw[prev + x - bpp] if prev is not None and x >= bpp else 0
            value = body[x]
            if f == 0:
                out = value
            elif f == 1:
                out = value + left
            elif f == 2:
                out = value + up
            elif f == 3:
                out = value + (left + up) // 2
            elif f == 4:
                out = value + paeth(left, up, up_left)
            else:
                raise AssertionError(f"bad filter {f}")
            raw[dst + x] = out & 0xFF
    return bytes(raw)


def deinterlace(filtered, width, height, depth, color_type):
    """Undo Adam7 pass layout using the same pass geometry as the encoder."""
    channels = CHANNELS[color_type]
    bits = channels * depth
    pixel_bytes = bits // 8
    row_bytes = (width * bits + 7) // 8
    raw = bytearray(row_bytes * height)
    offset = 0
    for x0, y0, dx, dy in ADAM7:
        pw = pass_extent(width, x0, dx)
        ph = pass_extent(height, y0, dy)
        if not pw or not ph:
            continue
        pass_row_bytes = (pw * bits + 7) // 8
        stride = pass_row_bytes + 1
        size = stride * ph
        if offset + size > len(filtered):
            raise AssertionError("truncated Adam7 pass data")
        pass_raw = unfilter(filtered[offset:offset + size], pw, ph,
                            depth, color_type)
        offset += size
        for py in range(ph):
            y = y0 + py * dy
            src = pass_raw[py * pass_row_bytes:(py + 1) * pass_row_bytes]
            for px in range(pw):
                x = x0 + px * dx
                if depth >= 8:
                    dst = y * row_bytes + x * pixel_bytes
                    raw[dst:dst + pixel_bytes] = \
                        src[px * pixel_bytes:(px + 1) * pixel_bytes]
                else:
                    src_bit = px * depth
                    value = ((src[src_bit // 8]
                              >> (8 - depth - src_bit % 8))
                             & ((1 << depth) - 1))
                    dst_bit = x * depth
                    shift = 8 - depth - dst_bit % 8
                    byte = y * row_bytes + dst_bit // 8
                    raw[byte] = ((raw[byte]
                                  & ~(((1 << depth) - 1) << shift))
                                 | (value << shift))
    if offset != len(filtered):
        raise AssertionError("trailing Adam7 pass data")
    return bytes(raw)


def decode_png(data):
    chunks = parse_chunks(data)
    if chunks[0][0] != b"IHDR":
        raise AssertionError("first chunk is not IHDR")
    width, height, depth, color_type, comp, filt, interlace = struct.unpack(
        ">IIBBBBB", chunks[0][1])
    if comp != 0 or filt != 0:
        raise AssertionError("unsupported input PNG")
    compressed = b"".join(payload for kind, payload in chunks if kind == b"IDAT")
    filtered = zlib.decompress(compressed)
    if interlace == 0:
        raw = unfilter(filtered, width, height, depth, color_type)
    elif interlace == 1:
        raw = deinterlace(filtered, width, height, depth, color_type)
    else:
        raise AssertionError("unsupported input PNG interlace method")
    return {
        "width": width, "height": height, "depth": depth,
        "color": color_type, "raw": raw, "chunks": chunks,
        "filtered_size": len(filtered),
    }


def unpack_samples(raw, width, height, depth):
    """Return one sample per pixel for a single-channel image."""
    if depth == 8:
        return raw[:width * height]
    row_bytes = (width * depth + 7) // 8
    mask = (1 << depth) - 1
    samples = bytearray(width * height)
    for y in range(height):
        row = raw[y * row_bytes:(y + 1) * row_bytes]
        for x in range(width):
            bit = x * depth
            shift = 8 - depth - bit % 8
            samples[y * width + x] = (row[bit // 8] >> shift) & mask
    return bytes(samples)


def rgba8(decoded, raw=None, width=None, height=None):
    """Expand an 8-bit image (or palette or frame) to RGBA8 pixels."""
    if raw is None:
        raw = decoded["raw"]
        width = decoded["width"]
        height = decoded["height"]
    depth = decoded["depth"]
    color = decoded["color"]
    chunks = decoded["chunks"]
    if color == 6:
        if depth != 8:
            raise AssertionError("rgba8 helper needs 8-bit input")
        return bytes(raw)
    if color == 2:
        if depth != 8:
            raise AssertionError("rgba8 helper needs 8-bit input")
        transparency = next((payload for kind, payload in chunks
                             if kind == b"tRNS"), b"")
        key = None
        if len(transparency) == 6:
            key = ((transparency[0] << 8) | transparency[1],
                   (transparency[2] << 8) | transparency[3],
                   (transparency[4] << 8) | transparency[5])
        out = bytearray()
        for i in range(0, len(raw), 3):
            pixel = tuple(raw[i:i + 3])
            out.extend(pixel)
            out.append(0 if pixel == key else 255)
        return bytes(out)
    if color == 4:
        if depth != 8:
            raise AssertionError("rgba8 helper needs 8-bit input")
        out = bytearray()
        for i in range(0, len(raw), 2):
            out.extend((raw[i], raw[i], raw[i], raw[i + 1]))
        return bytes(out)
    if color == 0:
        samples = unpack_samples(raw, width, height, depth)
        scale = 255 // ((1 << depth) - 1)
        out = bytearray()
        for value in samples:
            value *= scale
            out.extend((value, value, value, 255))
        return bytes(out)
    if color == 3:
        palette = next(payload for kind, payload in chunks if kind == b"PLTE")
        transparency = next((payload for kind, payload in chunks
                             if kind == b"tRNS"), b"")
        samples = unpack_samples(raw, width, height, depth)
        out = bytearray()
        for index in samples:
            base = index * 3
            out.extend(palette[base:base + 3])
            out.append(transparency[index] if index < len(transparency) else 255)
        return bytes(out)
    raise AssertionError(f"unsupported color type {color}")


def decode_apng(data):
    """Decode the default image and every animation frame."""
    base = decode_png(data)
    chunks = base["chunks"]
    width, height, depth, color_type, _, _, interlace = struct.unpack(
        ">IIBBBBB", chunks[0][1])
    frames = []
    actl = None
    pending = None
    frame_bytes = b""

    def finish():
        nonlocal pending, frame_bytes
        if pending is None:
            return
        if pending["default"]:
            raw = base["raw"]
        else:
            filtered = zlib.decompress(frame_bytes)
            if interlace == 0:
                raw = unfilter(filtered, pending["width"],
                               pending["height"], depth, color_type)
            elif interlace == 1:
                raw = deinterlace(filtered, pending["width"],
                                  pending["height"], depth, color_type)
            else:
                raise AssertionError("unsupported APNG interlace method")
        frame = dict(pending)
        frame["raw"] = raw
        frames.append(frame)
        pending = None
        frame_bytes = b""

    saw_idat = False
    for kind, payload in chunks:
        if kind == b"acTL":
            actl = struct.unpack(">II", payload)
        elif kind == b"fcTL":
            finish()
            sequence, fw, fh, fx, fy, delay_num, delay_den, dispose, blend = \
                struct.unpack(">IIIIIHHBB", payload)
            pending = {
                "sequence": sequence, "width": fw, "height": fh,
                "x": fx, "y": fy, "delay_num": delay_num,
                "delay_den": delay_den, "dispose": dispose,
                "blend": blend, "default": not saw_idat,
            }
        elif kind == b"IDAT":
            saw_idat = True
        elif kind == b"fdAT":
            frame_bytes += payload[4:]
        elif kind == b"IEND":
            finish()
    return {"default": base, "frames": frames, "actl": actl}


def png_row_filters(data):
    """Return the per-row filter bytes of a progressive pibp output."""
    decoded = decode_png(data)
    idat = b"".join(payload for kind, payload in decoded["chunks"]
                    if kind == b"IDAT")
    filtered = zlib.decompress(idat)
    bits = CHANNELS[decoded["color"]] * decoded["depth"]
    row_bytes = (decoded["width"] * bits + 7) // 8
    stride = row_bytes + 1
    if len(filtered) != stride * decoded["height"]:
        raise AssertionError("filtered size does not match image dimensions")
    return [filtered[y * stride] for y in range(decoded["height"])]


def parse_pibp(payload):
    if len(payload) < 24:
        raise AssertionError("piBP too short")
    version, flags = payload[0], payload[1]
    chunk_size, count = struct.unpack(">II", payload[4:12])
    total = struct.unpack(">Q", payload[12:20])[0]
    header_size, trailer_size = payload[20], payload[21]
    if version != 1:
        raise AssertionError("unexpected piBP version")
    if len(payload) != 24 + count * 16:
        raise AssertionError("bad piBP length")
    entries = []
    for i in range(count):
        offset, compressed, uncompressed = struct.unpack(
            ">QII", payload[24 + i * 16:40 + i * 16])
        entries.append((offset, compressed, uncompressed))
    return {
        "flags": flags, "chunk_size": chunk_size, "count": count,
        "total": total, "header_size": header_size,
        "trailer_size": trailer_size, "entries": entries,
    }


def run(binary, args, expect=0):
    result = subprocess.run([binary] + args, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)
    if result.returncode != expect:
        raise AssertionError(
            f"{' '.join(args)}: exit {result.returncode}, expected {expect}\n"
            f"stdout: {result.stdout}\nstderr: {result.stderr}")
    return result


def check_pibp(data, chunk_count):
    chunks = data["chunks"]
    idats = [payload for kind, payload in chunks if kind == b"IDAT"]
    pibp = [payload for kind, payload in chunks if kind == b"piBP"]
    if chunk_count == 1:
        if pibp:
            raise AssertionError("single chunk should not carry piBP")
        if len(idats) != 1:
            raise AssertionError("single chunk should have one IDAT")
        return
    if len(pibp) != 1:
        raise AssertionError("multi-chunk output needs one piBP")
    info = parse_pibp(pibp[0])
    if info["count"] != chunk_count or len(idats) != chunk_count:
        raise AssertionError("piBP count does not match IDAT count")
    if info["flags"] & 0x07 != 0x07:
        raise AssertionError("unexpected piBP flags")
    if info["header_size"] != 2 or info["trailer_size"] != 4:
        raise AssertionError("unexpected zlib wrapper sizes")
    if info["total"] != data["filtered_size"]:
        raise AssertionError("piBP total does not match filtered size")
    if info["entries"][0][0] != 2:
        raise AssertionError("first deflate chunk must follow the zlib header")
    if sum(entry[2] for entry in info["entries"]) != info["total"]:
        raise AssertionError("piBP uncompressed sizes do not sum to total")
    concat = b"".join(idats)
    for i, (offset, compressed, _) in enumerate(info["entries"]):
        if i:
            expect = info["entries"][i - 1][0] + info["entries"][i - 1][1]
            if offset != expect:
                raise AssertionError("non-contiguous piBP offsets")
        if offset + compressed > len(concat):
            raise AssertionError("piBP entry outside IDAT payload")
    offset, compressed, _ = info["entries"][-1]
    if offset + compressed + 4 != len(concat):
        raise AssertionError("Adler-32 is not at the end of the IDAT payload")
    if info["entries"][0][0] + info["entries"][0][1] != len(idats[0]):
        raise AssertionError("first IDAT has unexpected length")
    for index in range(1, len(idats) - 1):
        if len(idats[index]) != info["entries"][index][1]:
            raise AssertionError("middle IDAT has unexpected length")


def read_limit_constants():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    path = os.path.join(root, "include", "common.hpp")
    with open(path, "r", encoding="utf-8") as handle:
        text = handle.read()
    values = {}
    pattern = re.compile(
        r"constexpr\s+(?:uint\d+_t|size_t)\s+"
        r"(MAX_[A-Z0-9_]+)\s*=\s*([^;]+);")
    for name, expression in pattern.findall(text):
        for known, value in values.items():
            expression = re.sub(r"\b" + re.escape(known) + r"\b",
                                str(value), expression)
        expression = expression.replace("'", "")
        expression = re.sub(
            r"\b(0x[0-9A-Fa-f]+|\d+)(?:ULL|UL|LL|U|L)\b",
            r"\1", expression)
        if not re.fullmatch(r"[0-9A-Fa-fxX+\-*/()\s]+", expression):
            raise AssertionError(
                f"unsupported limit expression for {name}: {expression}")
        values[name] = int(eval(expression, {"__builtins__": {}}, {}))
    required = (
        "MAX_IMAGE_DIMENSION",
        "MAX_RAW_BYTES",
        "MAX_FILTERED_BYTES",
        "MAX_BUFFERED_DECODE_BYTES",
        "MAX_COMPRESSED_BYTES",
        "MAX_APNG_FRAME_BYTES",
        "MAX_APNG_COMPRESSED_BYTES",
        "MAX_INPUT_BYTES",
        "MAX_ANCILLARY_BYTES",
        "MAX_ANCILLARY_CHUNK",
        "MAX_PNG_CHUNKS",
        "MAX_PIBP_ENTRIES",
        "MAX_ANIMATION_FRAMES",
    )
    missing = [name for name in required if name not in values]
    if missing:
        raise AssertionError(
            "missing limit constants: " + ", ".join(missing))
    return root, values


def check_documented_limits(check):
    root, limits = read_limit_constants()
    mib = 1024 * 1024
    gib = 1024 * mib

    def mib_text(value):
        if value % mib:
            raise AssertionError(f"{value} is not a whole number of MiB")
        return f"{value // mib} MiB"

    def gib_text(value):
        if value % gib:
            raise AssertionError(f"{value} is not a whole number of GiB")
        return f"{value // gib} GiB"

    raw = limits["MAX_RAW_BYTES"]
    filtered_extra = limits["MAX_FILTERED_BYTES"] - raw
    if filtered_extra <= 0:
        raise AssertionError("filtered limit must exceed raw limit")
    header = [
        f"image width and height at most "
        f"{limits['MAX_IMAGE_DIMENSION']:,} pixels each",
        f"{mib_text(raw)} raw pixel data",
        f"{mib_text(raw)} + {mib_text(filtered_extra)} filtered data",
        f"{gib_text(limits['MAX_INPUT_BYTES'])} input",
        f"{mib_text(limits['MAX_COMPRESSED_BYTES'])} compressed IDAT data",
        f"{mib_text(limits['MAX_ANCILLARY_BYTES'])} ancillary metadata total "
        f"and {mib_text(limits['MAX_ANCILLARY_CHUNK'])} per chunk",
        f"{limits['MAX_PNG_CHUNKS']:,} PNG chunks",
        f"{limits['MAX_PIBP_ENTRIES']:,} piBP entries",
        f"{limits['MAX_ANIMATION_FRAMES']:,} APNG frames",
        f"{mib_text(limits['MAX_APNG_FRAME_BYTES'])} raw per APNG frame",
        f"{mib_text(raw)} raw for default image plus frames",
        f"{mib_text(limits['MAX_APNG_COMPRESSED_BYTES'])} compressed APNG "
        f"frame data total",
        f"{mib_text(limits['MAX_BUFFERED_DECODE_BYTES'])} combined "
        f"buffered-decode budget",
    ]
    api = [
        f"Image width/height: {limits['MAX_IMAGE_DIMENSION']:,} pixels each",
        f"Raw pixel data: {mib_text(raw)}",
        f"Filtered scanline data: {mib_text(raw)} + "
        f"{mib_text(filtered_extra)} filter bytes",
        f"Input: {gib_text(limits['MAX_INPUT_BYTES'])}",
        f"Compressed IDAT data: {mib_text(limits['MAX_COMPRESSED_BYTES'])}",
        f"Ancillary metadata: {mib_text(limits['MAX_ANCILLARY_BYTES'])} total, "
        f"{mib_text(limits['MAX_ANCILLARY_CHUNK'])} per chunk",
        f"PNG chunks: {limits['MAX_PNG_CHUNKS']:,}",
        f"`piBP` entries: {limits['MAX_PIBP_ENTRIES']:,}",
        f"APNG frames: {limits['MAX_ANIMATION_FRAMES']:,}",
        f"Raw APNG frame: {mib_text(limits['MAX_APNG_FRAME_BYTES'])}",
        f"APNG default image plus frames: {mib_text(raw)} raw",
        f"Compressed APNG frame data: "
        f"{mib_text(limits['MAX_APNG_COMPRESSED_BYTES'])} total",
        f"Buffered PNG decode: "
        f"{mib_text(limits['MAX_BUFFERED_DECODE_BYTES'])} combined input + "
        f"raw + filtered budget",
    ]
    technical = [
        f"| image width / height | "
        f"{limits['MAX_IMAGE_DIMENSION']:,} pixels each |",
        f"| raw pixel data | {mib_text(raw)} |",
        f"| filtered scanline data | {mib_text(raw)} + "
        f"{mib_text(filtered_extra)} filter bytes |",
        f"| compressed IDAT data | "
        f"{mib_text(limits['MAX_COMPRESSED_BYTES'])} |",
        f"| buffered PNG decode budget | "
        f"{mib_text(limits['MAX_BUFFERED_DECODE_BYTES'])} combined input "
        f"file + raw + filtered |",
        f"| input file | {gib_text(limits['MAX_INPUT_BYTES'])} |",
        f"| ancillary metadata (excluding `fdAT`) | "
        f"{mib_text(limits['MAX_ANCILLARY_BYTES'])} total, "
        f"{mib_text(limits['MAX_ANCILLARY_CHUNK'])} each |",
        f"| compressed APNG frame data | "
        f"{mib_text(limits['MAX_APNG_COMPRESSED_BYTES'])} per frame, "
        f"{mib_text(limits['MAX_APNG_COMPRESSED_BYTES'])} total |",
        f"| PNG chunks | {limits['MAX_PNG_CHUNKS']:,} |",
        f"| `piBP` entries | {limits['MAX_PIBP_ENTRIES']:,} |",
        f"| APNG frames | {limits['MAX_ANIMATION_FRAMES']:,} |",
        f"| one APNG frame | "
        f"{mib_text(limits['MAX_APNG_FRAME_BYTES'])} raw |",
        f"| APNG default image plus frames | {mib_text(raw)} raw |",
    ]
    checks = (
        (os.path.join(root, "include", "pibp.h"), header),
        (os.path.join(root, "docs", "api.md"), api),
        (os.path.join(root, "docs", "technical.md"), technical),
    )
    for path, fragments in checks:
        with open(path, "r", encoding="utf-8") as handle:
            text = handle.read()
        if path.endswith(".h"):
            text = re.sub(r"(?m)^\s*\*[ \t]*", "", text)
        normalized = " ".join(text.split())
        for fragment in fragments:
            check(fragment in normalized,
                  f"{os.path.relpath(path, root)} documents limit: {fragment}")


def main():
    if len(sys.argv) != 2:
        print("usage: integration.py /path/to/pibp", file=sys.stderr)
        return 2
    binary = os.path.abspath(sys.argv[1])
    if not os.path.isfile(binary):
        print(f"missing binary: {binary}", file=sys.stderr)
        return 2
    work = tempfile.mkdtemp(prefix="pibp-test-")
    failures = 0

    def check(condition, message):
        nonlocal failures
        if not condition:
            failures += 1
            print(f"FAIL: {message}")

    try:
        check_documented_limits(check)

        def rgb_row(y, width):
            row = bytearray()
            for x in range(width):
                row.extend(((x * 3 + y) & 0xFF, (y * 5) & 0xFF, (x ^ y) & 0xFF))
            return bytes(row)

        # 8-bit RGB with a gradient.
        width = height = 64
        rgb_rows = [rgb_row(y, width) for y in range(height)]
        rgb_raw = b"".join(rgb_rows)
        rgb = make_png(width, height, 8, 2, rgb_rows)
        with open(os.path.join(work, "rgb.png"), "wb") as handle:
            handle.write(rgb)

        # A row wider than 64 KiB exercises the unpacked bigram fallback.
        wide_width = 22000
        wide_rows = [bytes((i * 13 + y * 7) & 0xFF
                           for i in range(wide_width * 3))
                     for y in range(2)]
        wide_raw = b"".join(wide_rows)
        with open(os.path.join(work, "wide.png"), "wb") as handle:
            handle.write(make_png(wide_width, 2, 8, 2, wide_rows))

        # A larger image exercises the filter-strategy search.
        search_rows = [rgb_row(y, 512) for y in range(512)]
        search_png = make_png(512, 512, 8, 2, search_rows)
        with open(os.path.join(work, "search.png"), "wb") as handle:
            handle.write(search_png)

        # 8-bit RGBA noise-like data.
        rgba_rows = []
        for y in range(32):
            row = bytearray()
            for x in range(32):
                row.extend(((x * 17 + y * 3) & 0xFF, (x * 7 + y * 11) & 0xFF,
                            (x * y) & 0xFF, (x + y * 5) & 0xFF))
            rgba_rows.append(bytes(row))
        rgba = make_png(32, 32, 8, 6, rgba_rows)
        with open(os.path.join(work, "rgba.png"), "wb") as handle:
            handle.write(rgba)

        # 16-bit grayscale.
        gray16_rows = []
        for y in range(32):
            row = bytearray()
            for x in range(32):
                row.extend(struct.pack(">H", (x * 257 + y * 13) & 0xFFFF))
            gray16_rows.append(bytes(row))
        gray16 = make_png(32, 32, 16, 0, gray16_rows)
        with open(os.path.join(work, "gray16.png"), "wb") as handle:
            handle.write(gray16)

        # Palette with transparency.
        palette = bytes(i for i in range(256) for _ in range(3))
        palette_rows = [bytes((x + y * 3) & 0xFF for x in range(32))
                        for y in range(32)]
        palette_png = make_png(
            32, 32, 8, 3, palette_rows,
            extras=[(b"PLTE", palette), (b"tRNS", b"\x00\x01\x02\x03")])
        with open(os.path.join(work, "palette.png"), "wb") as handle:
            handle.write(palette_png)

        # 1-bit image.
        onebit_rows = [bytes([0b10101010] * 8) for _ in range(64)]
        onebit = make_png(64, 64, 1, 0, onebit_rows)
        with open(os.path.join(work, "onebit.png"), "wb") as handle:
            handle.write(onebit)

        # 4-bit palette image.
        pal4_rows = []
        for y in range(32):
            row = bytearray()
            for x in range(0, 32, 2):
                row.append((((x + y) & 0x0F) << 4) | ((x + y + 1) & 0x0F))
            pal4_rows.append(bytes(row))
        pal4 = make_png(32, 32, 4, 3, pal4_rows,
                        extras=[(b"PLTE", palette[:(1 << 4) * 3])])
        with open(os.path.join(work, "pal4.png"), "wb") as handle:
            handle.write(pal4)

        # Truecolor images with few enough colors to become palette images.
        small_colors = ((20, 30, 40), (240, 10, 70), (5, 200, 120),
                        (255, 255, 0), (90, 90, 90))
        small_rows = []
        for y in range(24):
            row = bytearray()
            for x in range(40):
                row.extend(small_colors[(x // 3 + y) % len(small_colors)])
            small_rows.append(bytes(row))
        with open(os.path.join(work, "palette-rgb.png"), "wb") as handle:
            handle.write(make_png(40, 24, 8, 2, small_rows))

        alpha_colors = ((10, 20, 30, 0), (10, 20, 30, 255),
                        (255, 0, 0, 128), (0, 255, 0, 255),
                        (0, 0, 255, 64), (1, 2, 3, 255),
                        (200, 100, 50, 255))
        alpha_rows = []
        for y in range(24):
            row = bytearray()
            for x in range(40):
                row.extend(alpha_colors[(x + y) % len(alpha_colors)])
            alpha_rows.append(bytes(row))
        with open(os.path.join(work, "palette-rgba.png"), "wb") as handle:
            handle.write(make_png(40, 24, 8, 6, alpha_rows))
        with open(os.path.join(work, "palette-rgba-sbit.png"), "wb") as handle:
            handle.write(make_png(
                40, 24, 8, 6, alpha_rows,
                extras=[(b"sBIT", bytes([8, 8, 8, 8]))]))

        key_rows = [bytes((0, 255, 0, 255, 0, 0)) * 20 for _ in range(24)]
        with open(os.path.join(work, "palette-trns.png"), "wb") as handle:
            handle.write(make_png(
                40, 24, 8, 2, key_rows,
                extras=[(b"tRNS", struct.pack(">HHH", 255, 0, 0))]))

        limit_rows = []
        for y in range(4):
            row = bytearray()
            for i in range(256):
                row.extend((i, (i * 3) & 0xFF, (i * 7) & 0xFF))
            limit_rows.append(bytes(row))
        with open(os.path.join(work, "palette-limit.png"), "wb") as handle:
            handle.write(make_png(256, 4, 8, 2, limit_rows))

        over_rows = []
        for y in range(4):
            row = bytearray()
            for i in range(257):
                row.extend((i & 0xFF, i >> 8, (i * 37) & 0xFF))
            over_rows.append(bytes(row))
        with open(os.path.join(work, "palette-over.png"), "wb") as handle:
            handle.write(make_png(257, 4, 8, 2, over_rows))

        # Palette reduction must consider the default image and every frame.
        pal_apng_default = [bytes((255, 0, 0, 0, 255, 0)) * 20
                            for _ in range(16)]
        pal_apng_frame = ([bytes((0, 0, 255, 255, 0, 0)) * 8
                           for _ in range(8)], 4, 4, 10, 100)
        with open(os.path.join(work, "palette-apng.png"), "wb") as handle:
            handle.write(make_apng(40, 16, 8, 2, pal_apng_default,
                                   [pal_apng_frame]))

        # 8-bit grayscale+alpha.
        graya_rows = []
        for y in range(32):
            row = bytearray()
            for x in range(32):
                row.extend(((x * 7 + y) & 0xFF, (x + y * 9) & 0xFF))
            graya_rows.append(bytes(row))
        graya = make_png(32, 32, 8, 4, graya_rows)
        with open(os.path.join(work, "graya.png"), "wb") as handle:
            handle.write(graya)

        # 16-bit RGB.
        rgb16_rows = []
        for y in range(16):
            row = bytearray()
            for x in range(16):
                row.extend(struct.pack(">HHH", (x * 4096 + y) & 0xFFFF,
                                       (y * 2048 + x) & 0xFFFF,
                                       (x * y) & 0xFFFF))
            rgb16_rows.append(bytes(row))
        rgb16 = make_png(16, 16, 16, 2, rgb16_rows)
        with open(os.path.join(work, "rgb16.png"), "wb") as handle:
            handle.write(rgb16)

        # Adam7 interlaced inputs are de-interlaced on read.
        il_width, il_height = 37, 45
        il_rows = [rgb_row(y, il_width) for y in range(il_height)]
        interlaced = make_interlaced_png(il_width, il_height, 8, 2, il_rows)
        with open(os.path.join(work, "interlaced.png"), "wb") as handle:
            handle.write(interlaced)

        # Interlaced 1-bit data exercises sub-byte pass packing.
        il1_rows = []
        for y in range(23):
            row = bytearray((43 + 7) // 8)
            for x in range(43):
                if (x * 7 + y * 5) % 3 == 0:
                    row[x // 8] |= 1 << (7 - x % 8)
            il1_rows.append(bytes(row))
        il1 = make_interlaced_png(43, 23, 1, 0, il1_rows)
        with open(os.path.join(work, "interlaced-1bit.png"), "wb") as handle:
            handle.write(il1)

        # Interlaced 4-bit palette data.
        il4_rows = []
        for y in range(31):
            row = bytearray()
            for x in range(0, 36, 2):
                row.append((((x + y) & 0x0F) << 4) | ((x + y + 1) & 0x0F))
            il4_rows.append(bytes(row))
        il4 = make_interlaced_png(36, 31, 4, 3, il4_rows,
                                  extras=[(b"PLTE", palette[:(1 << 4) * 3])])
        with open(os.path.join(work, "interlaced-4bit.png"), "wb") as handle:
            handle.write(il4)

        # APNG keeps its animation chunks while the default image is
        # re-encoded.
        apng_rows = [rgb_row(y, 64) for y in range(48)]
        apng_frames = []
        for frame in range(2):
            rows = []
            for y in range(12):
                row = bytearray()
                for x in range(16):
                    row.extend(((x * 17 + frame * 13) & 0xFF,
                                (y * 23 + frame * 7) & 0xFF,
                                (x * y + frame * 31) & 0xFF))
                rows.append(bytes(row))
            apng_frames.append((rows, frame * 3, frame * 2, 10, 100))
        apng = make_apng(64, 48, 8, 2, apng_rows, apng_frames,
                         split_fdat=True, frame_ops=((1, 1), (2, 0)))
        with open(os.path.join(work, "apng.png"), "wb") as handle:
            handle.write(apng)

        # APNG where the default image is not part of the animation.
        apng_plain = make_apng(64, 48, 8, 2, apng_rows, apng_frames,
                               default_in_animation=False, num_plays=3)
        with open(os.path.join(work, "apng-plain.png"), "wb") as handle:
            handle.write(apng_plain)

        # Interlaced APNG with interlaced default image and frame data.
        il_apng = make_apng(64, 48, 8, 2, apng_rows, apng_frames,
                            interlace=True, split_fdat=True)
        with open(os.path.join(work, "apng-interlaced.png"), "wb") as handle:
            handle.write(il_apng)

        # Interlaced APNG whose default image supplies the only frame.
        il_apng_default = make_interlaced_png(
            64, 48, 8, 2, apng_rows,
            extras=[(b"acTL", struct.pack(">II", 1, 0)),
                    (b"fcTL", struct.pack(">IIIIIHHBB", 0, 64, 48, 0, 0,
                                          10, 100, 0, 0))])
        with open(os.path.join(work, "apng-interlaced-default.png"),
                  "wb") as handle:
            handle.write(il_apng_default)

        # 4-bit palette APNG with a sub-rectangle frame.
        pal_apng_rows = []
        for y in range(24):
            row = bytearray()
            for x in range(0, 32, 2):
                row.append((((x + y) & 0x0F) << 4)
                           | ((x + y + 1) & 0x0F))
            pal_apng_rows.append(bytes(row))
        pal_frame_rows = []
        for y in range(10):
            row = bytearray()
            for x in range(0, 16, 2):
                row.append((((x + y + 3) & 0x0F) << 4)
                           | ((x + y + 4) & 0x0F))
            pal_frame_rows.append(bytes(row))
        pal_apng = make_apng(
            32, 24, 4, 3, pal_apng_rows,
            [(pal_frame_rows, 5, 4, 7, 50)],
            extras=[(b"PLTE", palette[:(1 << 4) * 3])])
        with open(os.path.join(work, "apng-palette.png"), "wb") as handle:
            handle.write(pal_apng)

        # 16-bit RGB APNG frame.
        apng16_frame_rows = []
        for y in range(6):
            row = bytearray()
            for x in range(6):
                row.extend(struct.pack(">HHH", (x * 3000 + y) & 0xFFFF,
                                       (y * 2000 + x) & 0xFFFF,
                                       (x * y * 7) & 0xFFFF))
            apng16_frame_rows.append(bytes(row))
        apng16 = make_apng(16, 16, 16, 2, rgb16_rows,
                           [(apng16_frame_rows, 2, 3, 5, 60)])
        with open(os.path.join(work, "apng-16bit.png"), "wb") as handle:
            handle.write(apng16)

        # Ancillary text chunk.
        meta_rows = [rgb_row(y, 32) for y in range(32)]
        meta = make_png(32, 32, 8, 2, meta_rows,
                        extras=[(b"tEXt", b"Comment\x00keep me")])
        with open(os.path.join(work, "meta.png"), "wb") as handle:
            handle.write(meta)

        # Safe-to-copy and standard color chunks survive by default;
        # unknown unsafe-to-copy chunks are dropped unless explicitly kept.
        mixed = make_png(32, 32, 8, 2, meta_rows,
                         extras=[(b"vpAg", b"keep-before"),
                                 (b"vpAG", b"drop-before"),
                                 (b"gAMA", struct.pack(">I", 45455))])
        mixed_parts = [PNG_SIG]
        for kind, payload in parse_chunks(mixed):
            if kind == b"IEND":
                mixed_parts.append(make_chunk(b"vpAg", b"keep-after"))
                mixed_parts.append(make_chunk(b"vpAG", b"drop-after"))
            mixed_parts.append(make_chunk(kind, payload))
        mixed = b"".join(mixed_parts)
        with open(os.path.join(work, "mixed.png"), "wb") as handle:
            handle.write(mixed)

        # Standard unsafe-to-copy color chunks are preserved by default and
        # by --strip-safe; unknown unsafe chunks stay dropped.
        color_meta_chunks = [
            (b"cHRM", struct.pack(">8I", 31270, 32900, 64000, 33000,
                                  30000, 60000, 15000, 6000)),
            (b"gAMA", struct.pack(">I", 45455)),
            (b"iCCP", b"icc\x00\x00" + zlib.compress(b"test profile")),
            (b"sBIT", bytes([8, 8, 8])),
            (b"sRGB", b"\x00"),
            (b"cICP", bytes([9, 16, 0, 1])),
            (b"vpAg", b"safe"),
            (b"vpAG", b"unknown-unsafe"),
            (b"dSIG", b"signature"),
        ]
        color_meta = make_png(32, 32, 8, 2, meta_rows,
                              extras=color_meta_chunks)
        color_meta_path = os.path.join(work, "color-meta.png")
        with open(color_meta_path, "wb") as handle:
            handle.write(color_meta)

        rgb_path = os.path.join(work, "rgb.png")
        multi_path = os.path.join(work, "rgb-multi.png")
        run(binary, ["-b", "4", "-p", "2", "-f", rgb_path, multi_path])
        multi = decode_png(open(multi_path, "rb").read())
        check(multi["raw"] == rgb_raw, "RGB round trip")
        check_pibp(multi, 3)

        single_path = os.path.join(work, "rgb-single.png")
        run(binary, ["-b", "512", "-p", "4", "-f", rgb_path, single_path])
        single = decode_png(open(single_path, "rb").read())
        check(single["raw"] == rgb_raw, "single-chunk RGB round trip")
        check_pibp(single, 1)

        # Re-encoding a pibp output replaces, rather than duplicates, piBP.
        reencoded = os.path.join(work, "rgb-reencoded.png")
        run(binary, ["-b", "4", "-p", "2", "-f", multi_path, reencoded])
        reencoded_data = decode_png(open(reencoded, "rb").read())
        check(reencoded_data["raw"] == rgb_raw, "re-encoded RGB round trip")
        check(sum(1 for kind, _ in reencoded_data["chunks"] if kind == b"piBP") == 1,
              "re-encoding keeps exactly one piBP")

        # Default auto filter search works on a larger image.
        search_out = os.path.join(work, "search-out.png")
        search_result = run(binary, ["-b", "128", "-p", "0", "-v", "-f",
                                     os.path.join(work, "search.png"),
                                     search_out])
        check("filter: " in search_result.stderr, "auto filter reports a strategy")
        search_decoded = decode_png(open(search_out, "rb").read())
        check(search_decoded["raw"] == b"".join(search_rows),
              "auto filter round trip")
        check_pibp(search_decoded,
                   sum(1 for kind, _ in search_decoded["chunks"]
                       if kind == b"IDAT"))

        # A piBP-tagged input above the parallel threshold is decoded chunk by
        # chunk with the requested worker count.
        search_again = os.path.join(work, "search-reencoded.png")
        search_again_result = run(binary, ["-b", "32", "-p", "2", "-v", "-f",
                                           search_out, search_again])
        check("decode:" in search_again_result.stderr,
              "piBP input uses parallel decode")
        check(decode_png(open(search_again, "rb").read())["raw"]
              == b"".join(search_rows), "piBP parallel decode round trip")

        # One worker decodes the same chunks sequentially.
        search_serial = os.path.join(work, "search-reencoded-serial.png")
        search_serial_result = run(binary, ["-b", "32", "-p", "1", "-v", "-f",
                                            search_out, search_serial])
        check("decode:" in search_serial_result.stderr,
              "single worker decodes piBP metadata")
        check(open(search_serial, "rb").read() == open(search_again, "rb").read(),
              "decode worker count does not change output")

        # Inconsistent piBP metadata is rejected instead of being ignored.
        broken_parts = [PNG_SIG]
        for kind, payload in parse_chunks(open(search_out, "rb").read()):
            if kind == b"piBP":
                data = bytearray(payload)
                data[24:32] = struct.pack(">Q", 3)  # no longer after zlib header
                payload = bytes(data)
            broken_parts.append(make_chunk(kind, payload))
        broken_path = os.path.join(work, "search-broken-pibp.png")
        with open(broken_path, "wb") as handle:
            handle.write(b"".join(broken_parts))
        broken_out = os.path.join(work, "search-broken-out.png")
        broken_result = run(binary, ["-b", "32", "-p", "2", "-v", "-f",
                                     broken_path, broken_out], expect=1)
        check("piBP" in broken_result.stderr,
              "bad piBP metadata is rejected")
        check(not os.path.exists(broken_out),
              "bad piBP metadata leaves no output")

        # Unknown piBP flag bits and IDAT misalignment are rejected.
        flag_parts = [PNG_SIG]
        for kind, payload in parse_chunks(open(search_out, "rb").read()):
            if kind == b"piBP":
                data = bytearray(payload)
                data[1] = 0x0F
                payload = bytes(data)
            flag_parts.append(make_chunk(kind, payload))
        flag_path = os.path.join(work, "search-extra-flag.png")
        with open(flag_path, "wb") as handle:
            handle.write(b"".join(flag_parts))
        run(binary, ["-f", flag_path, broken_out], expect=1)

        merged_parts = [PNG_SIG]
        merged_idats = []
        for kind, payload in parse_chunks(open(search_out, "rb").read()):
            if kind == b"IDAT":
                merged_idats.append(payload)
                continue
            if merged_idats:
                merged_parts.append(make_chunk(b"IDAT", b"".join(merged_idats)))
                merged_idats = []
            merged_parts.append(make_chunk(kind, payload))
        merged_path = os.path.join(work, "search-merged-idat.png")
        with open(merged_path, "wb") as handle:
            handle.write(b"".join(merged_parts))
        run(binary, ["-f", merged_path, broken_out], expect=1)

        # PNG parsing rejects trailing bytes, invalid chunk types, and
        # duplicate PLTE chunks.
        trailing_path = os.path.join(work, "trailing.png")
        with open(rgb_path, "rb") as handle:
            trailing_data = handle.read()
        with open(trailing_path, "wb") as handle:
            handle.write(trailing_data + b"X")
        trailing_result = run(binary, ["-f", trailing_path, broken_out],
                              expect=1)
        check("trailing" in trailing_result.stderr,
              "trailing data is rejected")

        # Extra bytes after the zlib stream inside the last IDAT are rejected.
        stream_chunks = parse_chunks(trailing_data)
        last_idat = max(i for i, (kind, _) in enumerate(stream_chunks)
                        if kind == b"IDAT")
        idat_parts = [PNG_SIG]
        for i, (kind, payload) in enumerate(stream_chunks):
            if i == last_idat:
                payload += b"\x00"
            idat_parts.append(make_chunk(kind, payload))
        idat_path = os.path.join(work, "trailing-idat-stream.png")
        with open(idat_path, "wb") as handle:
            handle.write(b"".join(idat_parts))
        idat_result = run(binary, ["-f", idat_path, broken_out], expect=1)
        check("trailing data" in idat_result.stderr,
              "trailing zlib bytes are rejected")

        type_parts = [PNG_SIG]
        for kind, payload in parse_chunks(trailing_data):
            if kind == b"IEND":
                type_parts.append(make_chunk(b"a1cD", b""))
            type_parts.append(make_chunk(kind, payload))
        type_path = os.path.join(work, "bad-chunk-type.png")
        with open(type_path, "wb") as handle:
            handle.write(b"".join(type_parts))
        type_result = run(binary, ["-f", type_path, broken_out], expect=1)
        check("chunk type" in type_result.stderr,
              "invalid chunk types are rejected")

        plte_parts = [PNG_SIG]
        duplicated = False
        for kind, payload in parse_chunks(palette_png):
            plte_parts.append(make_chunk(kind, payload))
            if kind == b"PLTE" and not duplicated:
                plte_parts.append(make_chunk(kind, payload))
                duplicated = True
        plte_path = os.path.join(work, "duplicate-plte.png")
        with open(plte_path, "wb") as handle:
            handle.write(b"".join(plte_parts))
        plte_result = run(binary, ["-f", plte_path, broken_out], expect=1)
        check("PLTE" in plte_result.stderr,
              "duplicate PLTE is rejected")

        # Thread count does not change the output.
        threaded = os.path.join(work, "rgb-threaded.png")
        run(binary, ["-b", "4", "-p", "1", "-f", rgb_path, threaded])
        check(open(threaded, "rb").read() == open(multi_path, "rb").read(),
              "single and multi-thread output differ")

        # Cutoff forces the one-shot path even with a small -b.
        cutoff_path = os.path.join(work, "rgb-cutoff.png")
        run(binary, ["-b", "4", "--cutoff", "1024", "-f", rgb_path, cutoff_path])
        cutoff = decode_png(open(cutoff_path, "rb").read())
        check(cutoff["raw"] == rgb_raw, "cutoff RGB round trip")
        check_pibp(cutoff, 1)

        for name, data in (("rgba", rgba), ("gray16", gray16),
                           ("palette", palette_png), ("pal4", pal4),
                           ("graya", graya), ("rgb16", rgb16),
                           ("onebit", onebit), ("meta", meta),
                           ("mixed", mixed)):
            src = os.path.join(work, name + ".png")
            dst = os.path.join(work, name + "-out.png")
            run(binary, ["-b", "4", "-f", src, dst])
            decoded = decode_png(open(dst, "rb").read())
            expected = decode_png(data)["raw"]
            check(decoded["raw"] == expected, f"{name} round trip")
            idat_count = sum(1 for kind, _ in decoded["chunks"] if kind == b"IDAT")
            check_pibp(decoded, idat_count)

        # Ancillary text survives.
        meta_out = decode_png(open(os.path.join(work, "meta-out.png"), "rb").read())
        texts = [payload for kind, payload in meta_out["chunks"] if kind == b"tEXt"]
        check(texts == [b"Comment\x00keep me"], "tEXt chunk preserved")

        mixed_out = decode_png(
            open(os.path.join(work, "mixed-out.png"), "rb").read())
        mixed_chunks = [(kind, payload) for kind, payload in mixed_out["chunks"]
                        if kind in (b"vpAg", b"vpAG", b"gAMA")]
        check(mixed_chunks == [(b"vpAg", b"keep-before"),
                               (b"gAMA", struct.pack(">I", 45455)),
                               (b"vpAg", b"keep-after")],
              "safe and standard chunks are preserved by default")

        color_kept_types = [b"cHRM", b"gAMA", b"iCCP", b"sBIT", b"sRGB",
                            b"cICP"]
        color_meta_types = color_kept_types + [b"vpAg", b"vpAG", b"dSIG"]

        def color_chunks_for(name, args):
            out_path = os.path.join(work, name)
            result = run(binary, ["-b", "4", "-p", "1"] + args + [
                "-f", color_meta_path, out_path])
            decoded = decode_png(open(out_path, "rb").read())
            chunks = [(kind, payload) for kind, payload in decoded["chunks"]
                      if kind in color_meta_types]
            check(decoded["raw"] == b"".join(meta_rows),
                  f"color chunk option {name} round trip")
            return chunks

        default_chunks = color_chunks_for("color-meta-default.png", [])
        check(default_chunks == [chunk for chunk in color_meta_chunks
                                 if chunk[0] in color_kept_types + [b"vpAg"]],
              "default keeps standard color and safe-to-copy chunks")
        strip_safe_chunks = color_chunks_for("color-meta-strip-safe.png",
                                             ["--strip-safe"])
        check(strip_safe_chunks == [chunk for chunk in color_meta_chunks
                                    if chunk[0] in color_kept_types],
              "--strip-safe keeps standard color chunks only")
        strip_all_chunks = color_chunks_for("color-meta-strip-all.png",
                                            ["--strip-all"])
        check(strip_all_chunks == [], "--strip-all drops optional chunks")
        strip_list_chunks = color_chunks_for(
            "color-meta-strip-list.png", ["--strip", "cHRM, vpAg"])
        check(strip_list_chunks == [chunk for chunk in color_meta_chunks
                                    if chunk[0] in
                                    [b"gAMA", b"iCCP", b"sBIT", b"sRGB",
                                     b"cICP", b"vpAG", b"dSIG"]
                                    and chunk[0] in color_kept_types],
              "--strip list removes listed chunks")
        keep_list_chunks = color_chunks_for(
            "color-meta-keep-list.png", ["--keep", "cHRM,vpAG"])
        check(keep_list_chunks == [chunk for chunk in color_meta_chunks
                                   if chunk[0] in [b"cHRM", b"vpAG"]],
              "--keep list retains only listed chunks")

        # Internal chunks (PLTE, tRNS, APNG) are retained by --strip-all.
        strip_all_palette = os.path.join(work, "palette-strip-all.png")
        run(binary, ["-b", "4", "--strip-all", "-f",
                     os.path.join(work, "palette.png"), strip_all_palette])
        stripped_palette = decode_png(open(strip_all_palette, "rb").read())
        check(stripped_palette["raw"] == decode_png(palette_png)["raw"],
              "--strip-all palette round trip")
        check(any(kind == b"tRNS" for kind, _ in stripped_palette["chunks"]),
              "--strip-all preserves tRNS")
        strip_all_apng = os.path.join(work, "apng-strip-all.png")
        apng_strip_src = os.path.join(work, "palette-apng.png")
        run(binary, ["-b", "4", "--strip-all", "-f",
                     apng_strip_src, strip_all_apng])
        stripped_apng = decode_apng(open(strip_all_apng, "rb").read())
        original_apng = decode_apng(open(apng_strip_src, "rb").read())
        check(rgba8(stripped_apng["default"]) == rgba8(
            original_apng["default"]) and len(stripped_apng["frames"])
            == len(original_apng["frames"]),
            "--strip-all preserves APNG frames")

        palette_out = decode_png(
            open(os.path.join(work, "palette-out.png"), "rb").read())
        check(any(kind == b"tRNS" for kind, _ in palette_out["chunks"]),
              "tRNS chunk preserved")

        # Truecolor images with at most 256 colors are converted losslessly to
        # an indexed palette with the smallest bit depth that fits.
        for name, expected_depth in (("palette-rgb", 4),
                                     ("palette-rgba", 4),
                                     ("palette-trns", 1),
                                     ("palette-limit", 8)):
            src = os.path.join(work, name + ".png")
            dst = os.path.join(work, name + "-reduced.png")
            result = run(binary, ["-b", "4", "-p", "2", "-v", "-f",
                                  src, dst])
            source = decode_png(open(src, "rb").read())
            reduced = decode_png(open(dst, "rb").read())
            check(reduced["color"] == 3, f"{name} becomes palette")
            check(reduced["depth"] == expected_depth,
                  f"{name} uses {expected_depth}-bit indices")
            check(rgba8(reduced) == rgba8(source),
                  f"{name} palette round trip")
            check("palette:" in result.stderr,
                  f"{name} reports palette reduction")
            plte = [payload for kind, payload in reduced["chunks"]
                    if kind == b"PLTE"]
            check(len(plte) == 1 and len(plte[0]) % 3 == 0,
                  f"{name} has one valid PLTE")

            again = os.path.join(work, name + "-reduced-again.png")
            run(binary, ["-b", "4", "-p", "2", "-f", dst, again])
            check(open(dst, "rb").read() == open(again, "rb").read(),
                  f"{name} palette output is stable")

        # Transparent truecolor pixels become tRNS entries.
        rgba_reduced = decode_png(
            open(os.path.join(work, "palette-rgba-reduced.png"),
                 "rb").read())
        trns = [payload for kind, payload in rgba_reduced["chunks"]
                if kind == b"tRNS"]
        check(len(trns) == 1 and trns[0] == b"\x00\xff\x80\xff@",
              "RGBA alpha values become palette tRNS")

        # --no-palette keeps truecolor output, and more than 256 colors are
        # left as truecolor even without the option.
        no_palette = os.path.join(work, "palette-rgb-no-palette.png")
        no_palette_result = run(binary, ["-b", "4", "--no-palette", "-f",
                                         os.path.join(work,
                                                      "palette-rgb.png"),
                                         no_palette])
        no_palette_data = decode_png(open(no_palette, "rb").read())
        check(no_palette_data["color"] == 2,
              "--no-palette keeps truecolor")
        check("palette:" not in no_palette_result.stderr,
              "--no-palette reports no reduction")
        check(rgba8(no_palette_data) == rgba8(decode_png(
            open(os.path.join(work, "palette-rgb.png"), "rb").read())),
            "--no-palette round trip")
        over = os.path.join(work, "palette-over-out.png")
        run(binary, ["-b", "4", "-f", os.path.join(work, "palette-over.png"),
                     over])
        over_data = decode_png(open(over, "rb").read())
        check(over_data["color"] == 2,
              "257 colors stay truecolor")
        check(not any(kind == b"PLTE" for kind, _ in over_data["chunks"]),
              "257 colors do not get a palette")
        check(rgba8(over_data) == rgba8(decode_png(
            open(os.path.join(work, "palette-over.png"), "rb").read())),
            "257-color round trip")
        rgb16_out = decode_png(
            open(os.path.join(work, "rgb16-out.png"), "rb").read())
        check(rgb16_out["color"] == 2 and rgb16_out["depth"] == 16,
              "16-bit truecolor stays truecolor")

        # APNG frames share the default image's palette.
        apng_pal_src = os.path.join(work, "palette-apng.png")
        apng_pal_dst = os.path.join(work, "palette-apng-out.png")
        run(binary, ["-b", "4", "-p", "2", "-f", apng_pal_src, apng_pal_dst])
        apng_before = decode_apng(open(apng_pal_src, "rb").read())
        apng_after = decode_apng(open(apng_pal_dst, "rb").read())
        check(apng_after["default"]["color"] == 3,
              "APNG default image becomes palette")
        check(rgba8(apng_after["default"])
              == rgba8(apng_before["default"]),
              "APNG default image palette round trip")
        for index, (old, new) in enumerate(zip(apng_before["frames"],
                                               apng_after["frames"])):
            check(rgba8(apng_after["default"], new["raw"], new["width"],
                        new["height"])
                  == rgba8(apng_before["default"], old["raw"], old["width"],
                           old["height"]),
                  f"APNG palette frame {index} round trip")

        # --interlace must pack the new palette indices through Adam7 too.
        pal_interlaced = os.path.join(work, "palette-rgb-adam7.png")
        run(binary, ["-b", "4", "-p", "2", "-f", "--interlace",
                     os.path.join(work, "palette-rgb.png"), pal_interlaced])
        pal_interlaced_data = decode_png(open(pal_interlaced, "rb").read())
        check(pal_interlaced_data["color"] == 3,
              "interlaced palette output stays indexed")
        check(rgba8(pal_interlaced_data) == rgba8(decode_png(
            open(os.path.join(work, "palette-rgb.png"), "rb").read())),
            "interlaced palette round trip")

        # Palette sBIT has three samples; the RGBA alpha sample is dropped.
        sbit_out = os.path.join(work, "palette-rgba-sbit-out.png")
        run(binary, ["-b", "4", "-f",
                     os.path.join(work, "palette-rgba-sbit.png"), sbit_out])
        sbit_data = decode_png(open(sbit_out, "rb").read())
        sbit_chunks = [payload for kind, payload in sbit_data["chunks"]
                       if kind == b"sBIT"]
        check(sbit_data["color"] == 3, "RGBA with sBIT becomes palette")
        check(sbit_chunks == [bytes([8, 8, 8])],
              "RGBA sBIT is reduced to three samples")

        # Every filter mode decodes to the same pixels.
        for mode in ("0", "1", "2", "3", "4", "adaptive", "entropy",
                     "bigrams", "bigent", "brute", "auto", "runlength",
                     "conditionalentropy", "lz77", "lz77entropy"):
            dst = os.path.join(work, f"filter-{mode}.png")
            run(binary, ["-b", "4", "--filter", mode, "-f", rgb_path, dst])
            decoded = decode_png(open(dst, "rb").read())
            check(decoded["raw"] == rgb_raw, f"filter {mode} round trip")

        # Wide rows take the unpacked bigram path on both sides of 64 KiB.
        for mode in ("bigrams", "bigent", "conditionalentropy"):
            dst = os.path.join(work, f"wide-{mode}.png")
            run(binary, ["-b", "128", "-p", "1", "--no-palette",
                         "--filter", mode, "-f",
                         os.path.join(work, "wide.png"), dst])
            decoded = decode_png(open(dst, "rb").read())
            check(decoded["raw"] == wide_raw, f"wide filter {mode} round trip")

        # Rows of repeated pixels filter to long runs of identical bigrams,
        # which exercises the two-at-a-time packed counting path.
        solid_width, solid_height = 48, 48
        solid_rows = [bytes([0x00, 0x7F, 0xFF]) * solid_width
                      for _ in range(solid_height // 2)]
        solid_rows += [bytes([0x5A]) * (solid_width * 3)
                       for _ in range(solid_height - solid_height // 2)]
        solid_raw = b"".join(solid_rows)
        solid_path = os.path.join(work, "solid.png")
        with open(solid_path, "wb") as handle:
            handle.write(make_png(solid_width, solid_height, 8, 2, solid_rows))
        solid_outputs = []
        for threads in ("1", "4"):
            dst = os.path.join(work, f"solid-bigent-{threads}.png")
            run(binary, ["-b", "8", "-p", threads, "--no-palette",
                         "--filter", "bigent", "-f", solid_path, dst])
            decoded = decode_png(open(dst, "rb").read())
            check(decoded["raw"] == solid_raw, "solid bigent round trip")
            solid_outputs.append(open(dst, "rb").read())
        check(solid_outputs[0] == solid_outputs[1],
              "solid bigent output is thread-count independent")

        # oxipng-compatible numbers select the same strategies as the names.
        for number, name in (("0", "none"), ("1", "sub"), ("2", "up"),
                             ("3", "average"), ("4", "paeth"), ("5", "minsum"),
                             ("6", "entropy"), ("7", "bigrams"),
                             ("8", "bigent"), ("9", "brute"),
                             ("10", "runlength"),
                             ("11", "conditionalentropy"),
                             ("12", "lz77"), ("13", "lz77entropy")):
            numeric = os.path.join(work, f"numeric-{number}.png")
            named = os.path.join(work, f"named-{name}.png")
            run(binary, ["-b", "16", "-p", "1", "--filter", number, "-f",
                         rgb_path, numeric])
            run(binary, ["-b", "16", "-p", "1", "--filter", name, "-f",
                         rgb_path, named])
            check(open(numeric, "rb").read() == open(named, "rb").read(),
                  f"filter {number} matches {name}")

        # Ranges expand like oxipng's --filters.
        ranged = os.path.join(work, "filter-range.png")
        run(binary, ["-b", "4", "--filter", "0-4", "-f", rgb_path, ranged])
        check(os.path.getsize(ranged)
              == min(os.path.getsize(os.path.join(work, f"filter-{mode}.png"))
                     for mode in ("0", "1", "2", "3", "4")),
              "filter ranges encode every strategy")

        # "all" is exactly 0-13.
        all_path = os.path.join(work, "filter-all.png")
        range_path = os.path.join(work, "filter-all-range.png")
        run(binary, ["-b", "4", "--filter", "all", "-f", rgb_path, all_path])
        run(binary, ["-b", "4", "--filter", "0-13", "-f", rgb_path, range_path])
        check(open(all_path, "rb").read() == open(range_path, "rb").read(),
              "all expands to 0-13")

        # Named presets expand to their documented candidate lists.
        for name, modes in (("fast", ("0", "13")),
                            ("good", ("0", "8", "9", "13"))):
            sizes = []
            for mode in modes:
                dst = os.path.join(work, f"preset-{name}-{mode}.png")
                run(binary, ["-b", "4", "--filter", mode, "-f",
                             rgb_path, dst])
                sizes.append(os.path.getsize(dst))
            preset_path = os.path.join(work, f"filter-{name}-set.png")
            explicit_path = os.path.join(work, f"filter-{name}-explicit.png")
            result = run(binary, ["-b", "4", "-v", "--filter", name, "-f",
                                  rgb_path, preset_path])
            check(f"best of {len(modes)}" in result.stderr,
                  f"{name} expands to {len(modes)} candidates")
            run(binary, ["-b", "4", "--filter", ",".join(modes), "-f",
                         rgb_path, explicit_path])
            check(open(preset_path, "rb").read()
                  == open(explicit_path, "rb").read(),
                  f"{name} expands to {','.join(modes)}")
            check(os.path.getsize(preset_path) == min(sizes),
                  f"{name} keeps the smallest of its candidates")

        # lz77 and lz77entropy share one greedy parse when both are selected.
        pair_image = os.path.join(work, "search.png")
        pair_sizes = {}
        for mode in ("12", "13"):
            dst = os.path.join(work, f"pair-{mode}.png")
            run(binary, ["-b", "32", "-p", "2", "--filter", mode, "-f",
                         pair_image, dst])
            pair_sizes[mode] = os.path.getsize(dst)
            check(decode_png(open(dst, "rb").read())["raw"]
                  == b"".join(search_rows), f"lz77 pair {mode} round trip")
        expected_pair = min(pair_sizes.values())
        if pair_sizes["12"] < pair_sizes["13"]:
            pair_winner = "12"
        elif pair_sizes["13"] < pair_sizes["12"]:
            pair_winner = "13"
        else:
            pair_winner = None
        for spec in ("12,13", "13,12"):
            dst = os.path.join(work, f"pair-{spec.replace(',', '-')}.png")
            run(binary, ["-b", "32", "-p", "2", "--filter", spec, "-f",
                         pair_image, dst])
            check(os.path.getsize(dst) == expected_pair,
                  "lz77 pair keeps the smallest candidate")
            check(decode_png(open(dst, "rb").read())["raw"]
                  == b"".join(search_rows), f"lz77 pair {spec} round trip")
            if pair_winner is not None:
                check(open(dst, "rb").read()
                      == open(os.path.join(work, f"pair-{pair_winner}.png"),
                              "rb").read(),
                      f"lz77 pair {spec} reuses parser decisions")

        # bigrams, bigent and conditionalentropy share one pair-count pass.
        family_sizes = {}
        for mode in ("7", "8", "11"):
            dst = os.path.join(work, f"family-{mode}.png")
            run(binary, ["-b", "32", "-p", "2", "--filter", mode, "-f",
                         pair_image, dst])
            family_sizes[mode] = os.path.getsize(dst)
            check(decode_png(open(dst, "rb").read())["raw"]
                  == b"".join(search_rows), f"bigram family {mode} round trip")
        for spec in ("7,8", "7,11", "8,11", "7,8,11", "11,8,7"):
            members = spec.split(",")
            dst = os.path.join(work, f"family-{spec.replace(',', '-')}.png")
            run(binary, ["-b", "32", "-p", "2", "--filter", spec, "-f",
                         pair_image, dst])
            best_size = min(family_sizes[mode] for mode in members)
            check(os.path.getsize(dst) == best_size,
                  f"bigram family {spec} keeps the smallest candidate")
            check(decode_png(open(dst, "rb").read())["raw"]
                  == b"".join(search_rows), f"bigram family {spec} round trip")
            winners = [mode for mode in members
                       if family_sizes[mode] == best_size]
            if len(winners) == 1:
                check(open(dst, "rb").read()
                      == open(os.path.join(work, f"family-{winners[0]}.png"),
                              "rb").read(),
                      f"bigram family {spec} reuses score decisions")

        # Cross-family reuse: the LZ77 pair and the bigram family can be
        # requested together in either order.  Each family's first candidate
        # performs its own shared analysis, so no candidate may consume an
        # unset or stale decision buffer from the other family.
        ui_width, ui_height, ui_seed = 96, 128, 2

        def ui_hash(x, y, salt):
            value = (x * 0x9E3779B1 ^ y * 0x85EBCA77
                     ^ salt * 0xC2B2AE3D) & 0xFFFFFFFF
            value ^= value >> 16
            value = (value * 0x7FEB352D) & 0xFFFFFFFF
            value ^= value >> 15
            value = (value * 0x846CA68B) & 0xFFFFFFFF
            return value & 0xFF

        ui_rows = []
        for y in range(ui_height):
            row = bytearray()
            for x in range(ui_width):
                band = (y // 12) % 3
                value = (30, 200, 120)[band]
                rect_x = ui_hash(0, ui_seed, 1) % 16
                if 8 <= y < ui_height - 8 and rect_x <= x < rect_x + 40:
                    value = (230, 60, 60)[(ui_seed + band) % 3]
                if y % 12 == 0:
                    value = 20
                if x % 24 == 0:
                    value = 10
                if (16 < y < ui_height - 16 and 60 <= x < ui_width - 40
                        and (y % 4) in (1, 2)
                        and ui_hash(x // 3, y, ui_seed) % 5 != 0):
                    value = 0 if ui_seed % 2 else 255
                row.extend((value, (value * 3) & 0xFF,
                            (value ^ 0x5A) & 0xFF))
            ui_rows.append(bytes(row))
        ui_png = os.path.join(work, "ui.png")
        with open(ui_png, "wb") as handle:
            handle.write(make_png(ui_width, ui_height, 8, 2, ui_rows))

        cross_images = (
            ("search", pair_image, b"".join(search_rows)),
            ("ui", ui_png, b"".join(ui_rows)),
            ("solid", solid_path, solid_raw),
        )
        cross_combos = (
            "12,13", "13,12",
            "7,8,11", "11,8,7",
            "12,13,7,8,11", "12,7,13,8,11", "13,12,7,8,11",
            "7,8,11,12,13", "7,12,8,13,11", "11,8,7,13,12",
        )
        for image_name, image_path, expected_raw in cross_images:
            standalone = {}
            for mode in ("7", "8", "11", "12", "13"):
                dst = os.path.join(work, f"cross-{image_name}-{mode}.png")
                run(binary, ["-b", "32", "-p", "2", "--no-palette",
                             "--filter", mode, "-f", image_path, dst])
                data = open(dst, "rb").read()
                decoded = decode_png(data)
                check(decoded["raw"] == expected_raw,
                      f"cross {image_name} {mode} round trip")
                standalone[mode] = {
                    "bytes": data,
                    "size": len(data),
                    "filters": png_row_filters(data),
                    "shape": (decoded["width"], decoded["height"],
                              decoded["depth"], decoded["color"]),
                }
            if image_name == "ui":
                # The first LZ77 candidate is the one that would skip the
                # bigram analysis in an affected implementation, so keep an
                # image where a bigram candidate wins and its decisions show.
                check(min(standalone[mode]["size"] for mode in ("7", "8", "11"))
                      < min(standalone[mode]["size"] for mode in ("12", "13")),
                      "cross ui image exercises a bigram winner")
            for spec in cross_combos:
                members = spec.split(",")
                dst = os.path.join(
                    work, f"cross-{image_name}-{spec.replace(',', '-')}.png")
                result = run(binary, ["-b", "32", "-p", "2", "-v",
                                      "--no-palette", "--filter", spec, "-f",
                                      image_path, dst])
                check(f"best of {len(members)}" in result.stderr,
                      f"cross {image_name} {spec} evaluates every candidate")
                data = open(dst, "rb").read()
                decoded = decode_png(data)
                check(decoded["raw"] == expected_raw,
                      f"cross {image_name} {spec} round trip")
                check(len(data) == min(standalone[mode]["size"]
                                       for mode in members),
                      f"cross {image_name} {spec} keeps the smallest")
                expected = members[0]
                for mode in members[1:]:
                    if standalone[mode]["size"] < standalone[expected]["size"]:
                        expected = mode
                check((decoded["width"], decoded["height"], decoded["depth"],
                       decoded["color"]) == standalone[expected]["shape"],
                      f"cross {image_name} {spec} keeps the image shape")
                check(data == standalone[expected]["bytes"],
                      f"cross {image_name} {spec} matches standalone output")
                check(png_row_filters(data)
                      == standalone[expected]["filters"],
                      f"cross {image_name} {spec} reuses row decisions")
                idat_count = sum(1 for kind, _ in decoded["chunks"]
                                 if kind == b"IDAT")
                check_pibp(decoded, idat_count)

        # "best" was removed in favour of "fast" and "good".
        run(binary, ["--filter", "best", "-f", rgb_path,
                     os.path.join(work, "filter-best-removed.png")], expect=2)

        # At most the fourteen concrete strategies may be listed.
        too_many = ",".join("0" for _ in range(15))
        run(binary, ["--filter", too_many, "-f", rgb_path,
                     os.path.join(work, "filter-too-many.png")], expect=2)
        run(binary, ["--filter", "0,auto", "-f", rgb_path,
                     os.path.join(work, "filter-auto-mixed.png")], expect=2)

        # Several filters are all encoded and the smallest output wins.
        search_path = os.path.join(work, "search.png")
        filter_sizes = {}
        for mode in ("none", "sub", "up", "average", "paeth", "minsum"):
            dst = os.path.join(work, f"candidate-{mode}.png")
            run(binary, ["-b", "32", "-p", "2", "--filter", mode, "-f",
                         search_path, dst])
            decoded = decode_png(open(dst, "rb").read())
            check(decoded["raw"] == b"".join(search_rows),
                  f"filter {mode} search round trip")
            filter_sizes[mode] = os.path.getsize(dst)
        best_path = os.path.join(work, "filter-best.png")
        best_result = run(binary, ["-b", "32", "-p", "2", "-v", "--filter",
                                   "0,1,2,3,4,5", "-f", search_path,
                                   best_path])
        check(os.path.getsize(best_path) == min(filter_sizes.values()),
              "multiple filters keep the smallest output")
        check("best of 6" in best_result.stderr,
              "verbose output reports the candidate count")
        check(decode_png(open(best_path, "rb").read())["raw"]
              == b"".join(search_rows), "multiple filters round trip")

        # 14 is not a selectable filter number (auto is internal).
        run(binary, ["--filter", "14", "-f", rgb_path,
                     os.path.join(work, "filter-bad.png")], expect=2)

        # Interlaced input is de-interlaced and round-trips pixel-exactly.
        for name, rows in (("interlaced", il_rows),
                           ("interlaced-1bit", il1_rows),
                           ("interlaced-4bit", il4_rows)):
            dst = os.path.join(work, name + "-out.png")
            run(binary, ["-b", "4", "-f",
                         os.path.join(work, name + ".png"), dst])
            decoded = decode_png(open(dst, "rb").read())
            check(decoded["raw"] == b"".join(rows), f"{name} round trip")
            interlace = struct.unpack(">IIBBBBB", decoded["chunks"][0][1])[6]
            check(interlace == 0, f"{name} output is progressive")
            check_pibp(decoded,
                       sum(1 for kind, _ in decoded["chunks"]
                           if kind == b"IDAT"))

        # --interlace writes Adam7 output as a single stream for testing.
        for name, rows in (("interlaced", il_rows),
                           ("interlaced-1bit", il1_rows),
                           ("interlaced-4bit", il4_rows)):
            dst = os.path.join(work, name + "-adam7.png")
            result = run(binary, ["-b", "4", "-p", "2", "-f", "-v",
                                  "--interlace",
                                  os.path.join(work, name + ".png"), dst])
            data = open(dst, "rb").read()
            decoded = decode_png(data)
            check(decoded["raw"] == b"".join(rows),
                  f"{name} interlaced encode round trip")
            interlace = struct.unpack(">IIBBBBB", decoded["chunks"][0][1])[6]
            check(interlace == 1, f"{name} output is interlaced")
            check("writing Adam7 output" in result.stderr,
                  f"{name} reports interlaced output")
            check_pibp(decoded, 1)

        # Interlaced auto selects per pass.  These images are small enough
        # that the sample covers every row, so it must not be worse than any
        # uniform fast strategy.
        for name in ("interlaced", "interlaced-1bit", "interlaced-4bit"):
            src = os.path.join(work, name + ".png")
            sizes = {}
            for mode in ("0", "1", "2", "3", "4", "5"):
                dst = os.path.join(work, f"{name}-auto-{mode}.png")
                run(binary, ["-b", "4", "-p", "2", "-f", "--interlace",
                             "--filter", mode, src, dst])
                sizes[mode] = os.path.getsize(dst)
            auto = os.path.join(work, f"{name}-auto.png")
            run(binary, ["-b", "4", "-p", "2", "-f", "--interlace",
                         "--filter", "auto", src, auto])
            check(os.path.getsize(auto) <= min(sizes.values()),
                  f"{name} interlaced auto is no worse than fixed strategies")

        # A larger image exercises the sampled per-pass auto selection.
        large_adam7 = os.path.join(work, "adam7-large.png")
        large_result = run(binary, ["-b", "32", "-p", "2", "-f", "-v",
                                    "--interlace", search_path, large_adam7])
        large_decoded = decode_png(open(large_adam7, "rb").read())
        check(large_decoded["raw"] == b"".join(search_rows),
              "large interlaced auto round trip")
        large_interlace = struct.unpack(
            ">IIBBBBB", large_decoded["chunks"][0][1])[6]
        check(large_interlace == 1, "large interlaced output is interlaced")
        check("filter: auto" in large_result.stderr,
              "large interlaced output reports auto selection")
        check_pibp(large_decoded, 1)

        # Interlaced output must be decodable and must round-trip through the
        # reader back to the same progressive bytes as the source.
        for mode in ("0", "9", "13"):
            dst = os.path.join(work, f"adam7-{mode}.png")
            run(binary, ["-b", "4", "-p", "2", "-f", "--interlace",
                         "--filter", mode,
                         os.path.join(work, "interlaced.png"), dst])
            back = os.path.join(work, f"adam7-{mode}-back.png")
            run(binary, ["-b", "4", "-p", "2", "-f", "--filter", mode,
                         dst, back])
            progressive = os.path.join(work, f"adam7-{mode}-progressive.png")
            run(binary, ["-b", "4", "-p", "2", "-f", "--filter", mode,
                         os.path.join(work, "interlaced.png"), progressive])
            check(open(back, "rb").read() == open(progressive, "rb").read(),
                  f"interlaced {mode} decodes back to progressive output")

        # Candidate selection still works for interlaced output.
        adam7_multi = os.path.join(work, "adam7-multi.png")
        multi_result = run(binary, ["-b", "4", "-p", "2", "-f", "-v",
                                    "--interlace", "--filter", "0,13",
                                    os.path.join(work, "interlaced.png"),
                                    adam7_multi])
        check("best of 2" in multi_result.stderr,
              "interlaced output evaluates every candidate")
        check(decode_png(open(adam7_multi, "rb").read())["raw"]
              == b"".join(il_rows), "interlaced multi-filter round trip")

        def check_apng(before, after, label):
            check(before["actl"] == after["actl"],
                  f"{label} acTL preserved")
            check(len(before["frames"]) == len(after["frames"]),
                  f"{label} frame count preserved")
            for index, (old, new) in enumerate(zip(before["frames"],
                                                   after["frames"])):
                for key in ("width", "height", "x", "y", "delay_num",
                            "delay_den", "dispose", "blend"):
                    check(old[key] == new[key],
                          f"{label} frame {index} {key} preserved")
                check(old["raw"] == new["raw"],
                      f"{label} frame {index} pixels round trip")

        # APNG frame data is decoded and re-encoded; fcTL metadata and the
        # default-image relationship are preserved.
        for name in ("apng", "apng-plain", "apng-interlaced",
                     "apng-interlaced-default", "apng-palette",
                     "apng-16bit"):
            source = os.path.join(work, name + ".png")
            dst = os.path.join(work, name + "-out.png")
            run(binary, ["-b", "4", "-p", "2", "-f", source, dst])
            before = decode_apng(open(source, "rb").read())
            after = decode_apng(open(dst, "rb").read())
            check_apng(before, after, name)
            check(after["default"]["raw"] == before["default"]["raw"],
                  f"{name} default image round trip")
            interlace = struct.unpack(
                ">IIBBBBB", after["default"]["chunks"][0][1])[6]
            check(interlace == 0, f"{name} output is progressive")
            check_pibp(after["default"],
                       sum(1 for kind, _ in after["default"]["chunks"]
                           if kind == b"IDAT"))
            again = os.path.join(work, name + "-again.png")
            run(binary, ["-b", "4", "-p", "2", "-f", dst, again])
            check_apng(after, decode_apng(open(again, "rb").read()),
                       f"{name} piBP round trip")

        # A frame whose compressed data exceeds the old 16 MiB ancillary
        # chunk limit must round-trip.  The input splits its fdAT stream into
        # two sub-16-MiB chunks; the writer must split its output as well.
        big_w, big_h = 4096, 1024
        rng = random.Random(1234)
        big_frame = [rng.getrandbits(big_w * 32).to_bytes(big_w * 4, "little")
                     for _ in range(big_h)]
        big_apng = make_apng(big_w, big_h, 8, 6, [bytes(big_w * 4)] * big_h,
                             [(big_frame, 0, 0, 10, 100)],
                             default_in_animation=False, split_fdat=True)
        big_src = os.path.join(work, "apng-big-fdat.png")
        big_dst = os.path.join(work, "apng-big-fdat-out.png")
        with open(big_src, "wb") as handle:
            handle.write(big_apng)
        run(binary, ["-b", "512", "-p", "2", "-f", big_src, big_dst])
        big_chunks = parse_chunks(open(big_dst, "rb").read())
        fdat_payloads = [payload for kind, payload in big_chunks
                         if kind == b"fdAT"]
        check(len(fdat_payloads) > 1,
              "large APNG frame is split across fdAT chunks")
        check(max(map(len, fdat_payloads)) <= 16 * 1024 * 1024,
              "large APNG fdAT chunks fit the old ancillary limit")
        stream = b"".join(payload[4:] for payload in fdat_payloads)
        filtered = zlib.decompress(stream)
        check(len(filtered) == big_h * (big_w * 4 + 1),
              "large APNG frame stream is intact")
        again = os.path.join(work, "apng-big-fdat-again.png")
        run(binary, ["-b", "512", "-p", "2", "-f", big_dst, again])

        # Frame filtering follows the selected strategy.
        apng_ref = decode_apng(
            open(os.path.join(work, "apng.png"), "rb").read())
        for mode in ("0", "9", "13"):
            dst = os.path.join(work, f"apng-filter-{mode}.png")
            run(binary, ["-b", "4", "-p", "2", "-f", "--filter", mode,
                         os.path.join(work, "apng.png"), dst])
            check_apng(apng_ref, decode_apng(open(dst, "rb").read()),
                       f"apng filter {mode}")

        # Adam7 APNG output interlaces the default image and every frame.
        for name in ("apng", "apng-plain", "apng-interlaced",
                     "apng-interlaced-default", "apng-palette",
                     "apng-16bit"):
            source = os.path.join(work, name + ".png")
            dst = os.path.join(work, name + "-adam7-out.png")
            run(binary, ["-b", "4", "-p", "2", "-f", "--interlace",
                         source, dst])
            before = decode_apng(open(source, "rb").read())
            after = decode_apng(open(dst, "rb").read())
            check_apng(before, after, f"{name} interlaced")
            interlace = struct.unpack(
                ">IIBBBBB", after["default"]["chunks"][0][1])[6]
            check(interlace == 1, f"{name} interlaced output is Adam7")
            check(not any(kind == b"piBP"
                          for kind, _ in after["default"]["chunks"]),
                  f"{name} interlaced output omits piBP")
            check_pibp(after["default"], 1)

        # Brute filtering also works for interlaced frames.
        apng_brute = os.path.join(work, "apng-interlaced-brute.png")
        run(binary, ["-b", "4", "-p", "2", "-f", "--interlace",
                     "--filter", "9", os.path.join(work, "apng.png"),
                     apng_brute])
        check_apng(apng_ref, decode_apng(open(apng_brute, "rb").read()),
                   "apng interlaced brute")

        # APNG fcTL dispose/blend operations must be in range.
        apng_src = parse_chunks(open(os.path.join(work, "apng.png"),
                                     "rb").read())
        bad_apng = []
        seen_default = False
        for kind, payload in apng_src:
            if kind == b"fcTL":
                if seen_default:
                    payload = payload[:24] + bytes((payload[24], 2))
                else:
                    seen_default = True
            bad_apng.append(make_chunk(kind, payload))
        bad_apng_path = os.path.join(work, "apng-bad-blend.png")
        with open(bad_apng_path, "wb") as handle:
            handle.write(PNG_SIG + b"".join(bad_apng))
        bad_blend = run(
            binary, ["-f", bad_apng_path,
                     os.path.join(work, "apng-bad-blend-out.png")],
            expect=1)
        check("invalid APNG fcTL" in bad_blend.stderr,
              "invalid APNG blend operation is rejected")

        # Excessive animation frame counts are rejected at acTL.
        huge_acTL = make_png(
            1, 1, 8, 0, [b"\x00"],
            extras=[(b"acTL", struct.pack(">II", 50001, 0))])
        huge_acTL_path = os.path.join(work, "apng-too-many-frames.png")
        with open(huge_acTL_path, "wb") as handle:
            handle.write(huge_acTL)
        huge_acTL_result = run(
            binary, ["-f", huge_acTL_path,
                     os.path.join(work, "apng-too-many-frames-out.png")],
            expect=1)
        check("invalid APNG frame count" in huge_acTL_result.stderr,
              "excessive APNG frame count is rejected")

        # Existing output needs -f.
        run(binary, ["-b", "4", rgb_path, multi_path], expect=1)
        run(binary, ["-b", "4", "-f", rgb_path, multi_path])

        # The input cannot be replaced by itself.
        input_before = open(rgb_path, "rb").read()
        same_result = run(binary, ["-b", "4", "-f", rgb_path, rgb_path],
                          expect=1)
        check("same file" in same_result.stderr,
              "input cannot be its own output")
        check(open(rgb_path, "rb").read() == input_before,
              "same-file rejection preserves the input")

        # Symlink outputs are refused rather than followed.
        link_path = os.path.join(work, "output-link.png")
        link_target = os.path.join(work, "output-link-target.png")
        try:
            os.symlink(link_target, link_path)
        except (OSError, NotImplementedError):
            pass
        else:
            link_result = run(binary, ["-f", rgb_path, link_path], expect=1)
            check("symlink" in link_result.stderr,
                  "symlink output is refused")
            check(not os.path.exists(link_target),
                  "symlink target is not created")

        # Symlink inputs are refused rather than followed.
        input_link = os.path.join(work, "input-link.png")
        try:
            os.symlink(rgb_path, input_link)
        except (OSError, NotImplementedError):
            pass
        else:
            input_link_result = run(
                binary, ["-f", input_link,
                         os.path.join(work, "input-link-out.png")], expect=1)
            check("regular file" in input_link_result.stderr,
                  "symlink input is refused")

        # Oversized dimensions are rejected before any large allocation.
        huge_ihdr = struct.pack(">IIBBBBB", 1000001, 1, 8, 0, 0, 0, 0)
        huge_path = os.path.join(work, "huge-dimensions.png")
        with open(huge_path, "wb") as handle:
            handle.write(PNG_SIG + make_chunk(b"IHDR", huge_ihdr)
                         + make_chunk(b"IEND", b""))
        huge_out = os.path.join(work, "huge-dimensions-out.png")
        huge_result = run(binary, ["-f", huge_path, huge_out], expect=1)
        check("dimensions" in huge_result.stderr,
              "oversized dimensions are rejected")

        large_ihdr = struct.pack(">IIBBBBB", 100000, 100000, 8, 6, 0, 0, 0)
        large_path = os.path.join(work, "huge-raw.png")
        with open(large_path, "wb") as handle:
            handle.write(PNG_SIG + make_chunk(b"IHDR", large_ihdr)
                         + make_chunk(b"IEND", b""))
        large_result = run(binary, ["-f", large_path, huge_out], expect=1)
        check("too large" in large_result.stderr,
              "oversized pixel data is rejected")

        # --print-diff reports the signed output size change from the input.
        def expected_diff(input_size, output_size):
            if input_size == output_size:
                return "0.0%\n"
            percent = (output_size - input_size) / input_size * 100.0
            return f"{percent:+.1f}%\n"

        diff_path = os.path.join(work, "rgb-diff.png")
        diff_result = run(binary, ["--print-diff", "-f", rgb_path, diff_path])
        check(diff_result.stdout == expected_diff(
            os.path.getsize(rgb_path), os.path.getsize(diff_path)),
              "--print-diff prints the size change")
        diff_input = os.path.join(work, "diff-input.png")
        with open(diff_input, "wb") as handle:
            handle.write(make_png(1, 1, 8, 2, [b"\xff\x00\x00"]))
        larger_path = os.path.join(work, "rgb-diff-larger.png")
        larger_result = run(binary, ["--print-diff", "-l", "0",
                                     "--no-palette", "--filter", "none",
                                     "-f", diff_input, larger_path])
        check(larger_result.stdout == expected_diff(
            os.path.getsize(diff_input), os.path.getsize(larger_path)),
              "--print-diff positive size change")
        check(larger_result.stdout.startswith("+"),
              "--print-diff prefixes increases with +")
        check(run(binary, ["-f", rgb_path,
                           os.path.join(work, "rgb-no-diff.png")]).stdout == "",
              "output stays quiet without --print-diff")
        check(run(binary, ["--force", rgb_path,
                           os.path.join(work, "rgb-no-diff.png")]).returncode == 0,
              "--force alias")

        # Near-zero size changes keep their sign.
        near_input = os.path.join(work, "diff-near-zero-input.png")
        near_output = os.path.join(work, "diff-near-zero-output.png")
        delta = os.path.getsize(larger_path) - os.path.getsize(diff_input)
        check(delta != 0, "--print-diff near-zero delta is nonzero")
        padding = max(100000, abs(delta) * 5000)
        with open(near_input, "wb") as handle:
            handle.write(PNG_SIG)
            for kind, payload in parse_chunks(open(diff_input, "rb").read()):
                if kind == b"IDAT":
                    handle.write(make_chunk(
                        b"tEXt", b"note\x00" + b"x" * padding))
                handle.write(make_chunk(kind, payload))
        near_result = run(binary, ["--print-diff", "-l", "0",
                                   "--no-palette", "--filter", "none",
                                   "-f", near_input, near_output])
        in_size = os.path.getsize(near_input)
        out_size = os.path.getsize(near_output)
        check(out_size - in_size == delta,
              "--print-diff near-zero preserves delta")
        check(abs((out_size - in_size) / in_size * 100.0) < 0.05,
              "--print-diff near-zero setup")
        expected_sign = "+0.0%\n" if out_size > in_size else "-0.0%\n"
        check(near_result.stdout == expected_sign,
              "--print-diff near-zero keeps sign")

        # Invalid or conflicting chunk selection options are usage errors.
        cli_out = os.path.join(work, "chunk-option-error.png")
        for chunk_args in (
                ["--strip", ""],
                ["--strip", "bad"],
                ["--strip", "tRNS"],
                ["--keep", "acTL"],
                ["--strip-safe", "--strip-all"],
                ["--strip-safe", "--strip", "tEXt"],
                ["--strip", "tEXt", "--keep", "tEXt"],
                ["--keep-safe"]):
            run(binary, chunk_args + [rgb_path, cli_out], expect=2)

        # Numeric options enforce their documented ranges and accept only
        # unsigned decimal digits (no leading whitespace or plus sign).
        bounds_out = os.path.join(work, "cli-bounds-out.png")
        for numeric_args in (
                ["-b", "3"],
                ["-b", "131073"],
                ["-b", " 4"],
                ["-b", "+4"],
                ["--cutoff", "131073"],
                ["--cutoff", "-1"],
                ["-l", "10"],
                ["-l", "+6"],
                ["-p", "-1"],
                ["-p", "65"],
                ["-p", "2x"]):
            run(binary, numeric_args + ["-f", rgb_path, bounds_out], expect=2)
        for numeric_args in (
                ["-b", "4"],
                ["-b", "131072"],
                ["--cutoff", "0"],
                ["--cutoff", "131072"],
                ["-p", "64"],
                ["-l", "0"],
                ["-l", "9"]):
            run(binary, numeric_args + ["-f", rgb_path, bounds_out])
            check(os.path.isfile(bounds_out),
                  f"valid numeric option {' '.join(numeric_args)}")

        # Help and version work without positional arguments.
        help_result = run(binary, ["--help"])
        check(help_result.returncode == 0, "--help")
        for option in ("-b N", "-p N", "-l N", "-o FILE",
                       "-f, --force", "-v, --verbose",
                       "-h, --help", "-V, --version"):
            check(option in help_result.stdout, f"--help lists {option}")
        check("--print-diff" not in help_result.stdout,
              "short --help omits expanded options")
        verbose_help = run(binary, ["--help", "--verbose"])
        check(verbose_help.returncode == 0, "--help --verbose")
        for option in ("--cutoff", "--filter", "--interlace", "--strip",
                       "--keep", "--strip-safe", "--strip-all",
                       "--print-diff"):
            check(option in verbose_help.stdout,
                  f"--help --verbose lists {option}")
        check(run(binary, ["--verbose", "--help"]).stdout
              == verbose_help.stdout,
              "help option order is irrelevant")
        check(run(binary, ["--version"]).returncode == 0, "--version")

        if shutil.which("identify"):
            for name in ("rgb-multi.png", "rgba-out.png", "palette-out.png",
                         "gray16-out.png", "onebit-out.png"):
                result = subprocess.run(["identify", os.path.join(work, name)],
                                        stdout=subprocess.DEVNULL,
                                        stderr=subprocess.DEVNULL)
                check(result.returncode == 0, f"identify {name}")

        if failures:
            print(f"{failures} test(s) failed", file=sys.stderr)
            return 1
        print("all tests passed")
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
