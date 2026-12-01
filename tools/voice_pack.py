#!/usr/bin/env python3
"""Fan voice acting for the cutscenes: cut scene recordings into one clip per text box, for the game (st_voice.hpp).

    python tools/voice_pack.py <rom.nds> <recordings dir> <game data dir>/voice [--lang French] [--words-dir D]

A recording is one scene read in order, named after the scene in the voice script (e.g. ``D01_05-S2.wav``: file
``demo01_05.bmg``, its second group of messages; the groups are the runs of messages between the empty ones, as in the
script). Each recording is transcribed with faster-whisper (word timestamps), its words lined up with the scene's
text, and cut between text boxes at the quietest point of the pause between them. Out:

  <out>/<file>-<message>[-<box>].wav   16-bit mono PCM, 10 ms fades, the silence around it trimmed
  <out>/index.txt                      what the game needs to know each box when it is drawn (st_voice.hpp)
  <out>/cuts.txt                       where each clip was cut in its recording, to check by ear

The text and the recordings stay on this PC (game data: never in the repository).
"""
import argparse
import difflib
import json
import os
import re
import struct
import subprocess
import sys
import unicodedata
import wave

import numpy as np

NAME = "\x01"  # the player's name in a box's text (index.txt)


# ---- the ROM's files and messages ----

def rom_files(rom):
    d = open(rom, "rb").read()
    fnt, _, fat, fat_size = struct.unpack_from("<IIII", d, 0x40)
    table = [struct.unpack_from("<II", d, fat + i * 8) for i in range(fat_size // 8)]

    def walk(dir_id, path):
        sub, first, _ = struct.unpack_from("<IHH", d, fnt + (dir_id & 0xFFF) * 8)
        p, fid = fnt + sub, first
        while d[p]:
            b = d[p]
            p += 1
            name = d[p:p + (b & 0x7F)].decode("latin1")
            p += b & 0x7F
            if b & 0x80:
                yield from walk(struct.unpack_from("<H", d, p)[0], path + name + "/")
                p += 2
            else:
                s, e = table[fid]
                yield path + name, d[s:e]
                fid += 1

    return dict(walk(0xF000, ""))


def bmg_messages(data):
    """Each message as a list of text runs and (group, type, params) tags."""
    secs, o = {}, 0x20
    while o + 8 <= len(data):
        size = struct.unpack_from("<I", data, o + 4)[0]
        secs[data[o:o + 4]] = o
        if not size:
            break
        o += size
    inf = secs[b"INF1"]
    count, entry = struct.unpack_from("<HH", data, inf + 8)
    dat = secs[b"DAT1"] + 8
    out = []
    for i in range(count):
        j = dat + struct.unpack_from("<I", data, inf + 16 + i * entry)[0]
        toks, txt = [], ""
        while True:
            c = struct.unpack_from("<H", data, j)[0]
            if c == 0:
                break
            if c == 0x1A:
                n, grp, typ = data[j + 2], data[j + 3], struct.unpack_from("<H", data, j + 4)[0]
                if txt:
                    toks.append(txt)
                    txt = ""
                toks.append((grp, typ, data[j + 6:j + n]))
                j += n
            else:
                txt += chr(c)
                j += 2
        if txt:
            toks.append(txt)
        out.append(toks)
    return out


def boxes(toks):
    """A message's text boxes as the game shows them (two lines each; the slow, timed narration: one per timer), as
    text with NAME for the player's name. The answers offered to the player are left out."""
    stream, i = [], 0
    while i < len(toks):
        x = toks[i]
        if isinstance(x, tuple) and x[0] == 0 and x[1] in (0, 1, 2) and i + 1 < len(toks) and isinstance(toks[i + 1], str):
            i += 2  # an answer
            continue
        stream.append(x)
        i += 1
    lines = [[]]
    for x in stream:
        if isinstance(x, str):
            for k, part in enumerate(x.split("\n")):
                if k:
                    lines.append([])
                if part:
                    lines[-1].append(part)
        else:
            lines[-1].append(x)
    timed = lambda ln: bool(ln) and isinstance(ln[0], tuple) and ln[0][:2] == (0, 15)
    slow = any(isinstance(x, tuple) and x[:2] == (0, 10) for ln in lines for x in ln)
    groups = []
    if slow or any(timed(ln) for ln in lines[1:]):
        for ln in lines:
            if timed(ln) or not groups:
                groups.append([])
            groups[-1].append(ln)
    else:
        groups = [lines[k:k + 2] for k in range(0, len(lines), 2)]
    out = []
    for g in groups:
        text = " ".join("".join(NAME if isinstance(x, tuple) and x[0] == 254 else x for x in ln
                                if isinstance(x, str) or x[0] == 254).strip() for ln in g)
        text = re.sub(r"\s+", " ", text).strip()
        if text:
            out.append(text)
    return out


def scenes(messages, stem):
    """{scene name: [(clip id, box text)]}: the runs of messages between empty ones."""
    out, n, empty = {}, 0, True
    for i, toks in enumerate(messages):
        if not any(isinstance(x, str) and x.strip() for x in toks):
            empty = True
            continue
        if empty:
            n += 1
            out[f"D{stem}-S{n}"] = []
        empty = False
        bx = boxes(toks)
        for k, text in enumerate(bx):
            out[f"D{stem}-S{n}"].append((f"{stem}-{i:03d}" + (f"-{k + 1}" if len(bx) > 1 else ""), text))
    return out


def squeeze(text):
    return re.sub(r"\s+", "", text)


def needed_letters(text, others):
    """Letters of `text` (no spaces) after which no other box of the game starts the same way (at least 10)."""
    t = squeeze(text)
    longest = 0
    for o in others:
        if o == t:
            continue
        k = 0
        while k < len(t) and k < len(o) and t[k] == o[k]:
            k += 1
        longest = max(longest, k)
    return min(len(t), max(10, longest + 1))


# ---- lining the recordings up with the text ----

def words_of(text):
    t = unicodedata.normalize("NFD", text.replace(NAME, " link ").lower())
    t = "".join(c for c in t if unicodedata.category(c) != "Mn").replace("œ", "oe")
    return re.findall(r"[a-z0-9]+", t)


def transcribe(path, cache):
    if cache and os.path.exists(cache):
        return json.load(open(cache, encoding="utf-8"))
    from faster_whisper import WhisperModel
    model = WhisperModel(os.environ.get("ST_WHISPER_MODEL", "medium"), device="cpu", compute_type="int8",
                         download_root=os.environ.get("ST_WHISPER_DIR"))
    raw = subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-i", path, "-ac", "1", "-ar", "16000", "-f", "f32le", "-"],
                         capture_output=True, check=True).stdout
    segs, _ = model.transcribe(np.frombuffer(raw, np.float32), language="fr", word_timestamps=True, beam_size=5,
                               condition_on_previous_text=False)
    words = [{"w": w.word, "s": w.start, "e": w.end} for s in segs for w in s.words]
    if cache:
        json.dump(words, open(cache, "w", encoding="utf-8"), ensure_ascii=False)
    return words


def load_mono(path):
    raw = subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-i", path, "-ac", "1", "-f", "s16le", "-"],
                         capture_output=True, check=True).stdout
    rate = int(json.loads(subprocess.run(["ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries",
                                          "stream=sample_rate", "-of", "json", path], capture_output=True,
                                         check=True).stdout)["streams"][0]["sample_rate"])
    return np.frombuffer(raw, np.int16).astype(np.float32), rate


def energy(x, rate, hop=0.01):
    h = int(rate * hop)
    n = len(x) // h
    e = np.sqrt(np.mean(x[:n * h].reshape(n, h) ** 2, axis=1) + 1e-9)
    db = 20 * np.log10(e / 32768)
    return np.convolve(db, np.ones(3) / 3, "same"), hop


def cut_scene(path, items, words, out_dir, log):
    """Cuts `path` into one clip per box of `items` ([(clip id, text)])."""
    script, owner = [], []
    for b, (_, text) in enumerate(items):
        for w in words_of(text):
            script.append(w)
            owner.append(b)
    heard, times = [], []
    for w in words:
        for part in words_of(w["w"]):
            heard.append(part)
            times.append((w["s"], w["e"]))
    sm = difflib.SequenceMatcher(None, script, heard, autojunk=False)
    at = {}
    for a, b, n in sm.get_matching_blocks():
        for k in range(n):
            at[a + k] = b + k
    # Each box's first and last heard word.
    first, last = [None] * len(items), [None] * len(items)
    for si, hi in sorted(at.items()):
        b = owner[si]
        if first[b] is None:
            first[b] = times[hi][0]
        last[b] = times[hi][1]
    x, rate = load_mono(path)
    db, hop = energy(x, rate)
    floor = np.percentile(db, 10)
    quiet = floor + 8
    total = len(x) / rate
    # Boxes nothing was heard of: share out the time between their neighbours.
    for b in range(len(items)):
        if first[b] is None:
            prev = next((last[k] for k in range(b - 1, -1, -1) if last[k] is not None), 0.0)
            nxt = next((first[k] for k in range(b + 1, len(items)) if first[k] is not None), total)
            first[b], last[b] = prev, nxt
            log.append(f"  ! {items[b][0]}: not heard, cut between its neighbours")
    # Cut between boxes at the quietest point of the pause between them.
    cuts = [0.0]
    for b in range(len(items) - 1):
        a, c = last[b], first[b + 1]
        if c < a:
            a, c = c, a
        lo, hi = int(max(0, a - 0.15) / hop), int(min(total, c + 0.05) / hop) + 1
        k = lo + int(np.argmin(db[lo:hi])) if hi > lo else lo
        cuts.append(max(cuts[-1], k * hop))
    cuts.append(total)
    os.makedirs(out_dir, exist_ok=True)
    for b, (cid, text) in enumerate(items):
        s, e = cuts[b], cuts[b + 1]
        i0, i1 = int(s / hop), max(int(s / hop) + 1, int(e / hop))
        loud = np.nonzero(db[i0:i1] > quiet)[0]
        if len(loud):  # trim the silence around the line, keeping a little air
            s2 = max(s, (i0 + loud[0]) * hop - 0.08)
            e2 = min(e, (i0 + loud[-1] + 1) * hop + 0.15)
        else:
            s2, e2 = s, e
        clip = x[int(s2 * rate):int(e2 * rate)].copy()
        fade = min(len(clip) // 2, int(rate * 0.01))
        if fade:
            clip[:fade] *= np.linspace(0, 1, fade)
            clip[-fade:] *= np.linspace(1, 0, fade)
        with wave.open(os.path.join(out_dir, cid + ".wav"), "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(rate)
            w.writeframes(np.clip(clip, -32768, 32767).astype(np.int16).tobytes())
        log.append(f"  {cid:14s} {s2:7.2f} - {e2:7.2f}  {e2 - s2:5.2f}s  {text.replace(NAME, '<nom>')}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("rom")
    ap.add_argument("recordings")
    ap.add_argument("out")
    ap.add_argument("--lang", default="French")
    ap.add_argument("--words-dir", help="keep each recording's transcription here (and reuse it)")
    args = ap.parse_args()
    sys.stdout.reconfigure(encoding="utf-8")

    files = rom_files(args.rom)
    prefix = f"{args.lang}/Message/"
    all_boxes, scene_items = [], {}
    for name, data in sorted(files.items()):
        if not name.startswith(prefix) or not name.endswith(".bmg"):
            continue
        msgs = bmg_messages(data)
        for toks in msgs:
            all_boxes += [squeeze(t) for t in boxes(toks)]
        stem = name[len(prefix):-4]
        if stem.startswith("demo") and stem != "demo":
            scene_items.update(scenes(msgs, stem[4:]))

    log, index = [], []
    for rec in sorted(os.listdir(args.recordings)):
        scene = os.path.splitext(rec)[0]
        if scene not in scene_items:
            if rec.lower().endswith((".wav", ".flac", ".mp3", ".ogg")):
                print(f"{rec}: no scene called {scene} (names as in the voice script, e.g. D01_05-S2)")
            continue
        items = scene_items[scene]
        cache = os.path.join(args.words_dir, rec + ".json") if args.words_dir else None
        words = transcribe(os.path.join(args.recordings, rec), cache)
        log.append(f"{rec}: {len(items)} boxes")
        cut_scene(os.path.join(args.recordings, rec), items, words, args.out, log)
        for cid, text in items:
            index.append(f"{cid}\t{needed_letters(text, all_boxes)}\t{squeeze(text)}")
        print(f"{rec}: {len(items)} clips")
    # Clips made before (other recordings) stay in the index.
    old = os.path.join(args.out, "index.txt")
    have = {row.split("\t")[0] for row in index}
    if os.path.exists(old):
        index += [r for r in open(old, encoding="utf-8").read().splitlines()
                  if r and not r.startswith("#") and r.split("\t")[0] not in have]
    with open(old, "w", encoding="utf-8", newline="\n") as f:
        f.write("# clip\tletters needed\ttext (no spaces; \\x01 = the player's name): tools/voice_pack.py\n")
        f.write("\n".join(sorted(index)) + "\n")
    with open(os.path.join(args.out, "cuts.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(log) + "\n")
    print("\n".join(log))


if __name__ == "__main__":
    main()
