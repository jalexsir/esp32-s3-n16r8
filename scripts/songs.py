"""Перед збіркою перетворює songs/*.ino (формат arduino-songs) на songs.h для прошивки.

Розуміє й файли, де ноти записані викликами tone(пін, частота, мс); delay(мс);
З файлів беруться лише числа, код із них не виконується.
"""
import json
import re
import urllib.request
from pathlib import Path


def parse_calls(text):
    """Формат tone(пін, частота, мс); delay(мс); - так пишуть конвертери з MIDI."""
    notes = []
    sounding = 0  # скільки мс поточної ноти ще не покрито паузами delay
    num = r"\s*(\d+(?:\.\d+)?)\s*"
    for freq, length, pause in re.findall(r"\btone\s*\(\s*\w+\s*," + num + "," + num + r"\)|\bdelay\s*\(" + num + r"\)", text):
        if freq:
            sounding = min(int(float(length)), 60000)
            notes.append((int(float(freq)), sounding))
        else:
            rest = int(float(pause)) - sounding
            sounding = max(-rest, 0)
            if rest > 0:
                notes.append((0, min(rest, 60000)))
    if not any(f for f, _ in notes):
        raise ValueError("no 'melody[]' or tone() notes found")
    return notes


def parse_song(text):
    """Повертає список (частота, мс): для кожної ноти 90% часу звук і 10% тиша."""
    text = re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)
    defines = {k: int(v) for k, v in re.findall(r"#define\s+(\w+)\s+(\d+)", text)}
    tempo = re.search(r"\btempo\s*=\s*(\d+)", text)
    melody = re.search(r"\bmelody\s*\[[^\]]*\][^={]*=\s*\{(.*?)\}", text, flags=re.S)
    if not melody:
        return parse_calls(text)
    if not tempo or int(tempo[1]) == 0:
        raise ValueError("no 'tempo' found")
    values = []
    for token in filter(None, (t.strip() for t in melody[1].split(","))):
        values.append(defines[token] if token in defines else int(token))
    if not values or len(values) % 2:
        raise ValueError("melody[] must hold note, duration pairs")
    whole = 60000 * 4 // int(tempo[1])
    notes = []
    for freq, div in zip(values[::2], values[1::2]):
        if div == 0 or not 0 <= freq <= 20000:
            raise ValueError("bad note %d, %d" % (freq, div))
        ms = whole // abs(div)
        if div < 0:  # від'ємна тривалість - нота з крапкою
            ms = ms * 3 // 2
        ms = min(ms, 60000)
        notes += [(freq, ms * 9 // 10), (0, ms - ms * 9 // 10)]
    return notes


def new_year_song(folder):
    """Новорічна пісня: власний файл із songs/newyear/, а якщо його немає - default.ino."""
    files = sorted(folder.glob("*.ino"), key=lambda f: (f.name == "default.ino", f.name))
    for f in files:
        try:
            song = (f.stem, parse_song(f.read_text(encoding="utf-8", errors="replace")))
            print("Songs: New Year: %s" % ascii(f.stem))
            return song
        except ValueError as e:
            print("Songs: SKIPPED newyear/%s: %s" % (ascii(f.name), e))
    return None


def render(songs, new_year):
    out = ["// Згенеровано scripts/songs.py із папки songs/. Не редагуйте.", "#pragma once"]
    for i, (_, notes) in enumerate(songs):
        out.append("const Note SONG_%d[] = {%s};" % (i, ",".join("{%d,%d}" % n for n in notes)))
    if new_year:
        out.append("const Note NEW_YEAR_NOTES[] = {%s};" % ",".join("{%d,%d}" % n for n in new_year[1]))
        out.append("const Song NEW_YEAR_SONG = {%s, NEW_YEAR_NOTES, %d};" % (json.dumps(new_year[0]), len(new_year[1])))
    else:
        out.append("const Song NEW_YEAR_SONG = {nullptr, nullptr, 0};")
    out.append("const Song SONGS[] = {")
    out += ["  {%s, SONG_%d, %d}," % (json.dumps(name), i, len(n)) for i, (name, n) in enumerate(songs)]
    out += ["  {nullptr, nullptr, 0}  // кінець списку", "};", "const size_t SONG_COUNT = %d;" % len(songs)]
    return "\n".join(out) + "\n"


def generate(songs_dir, header, default_url):
    files = sorted(songs_dir.glob("*.ino"))
    if not files and default_url:
        target = songs_dir / default_url.rsplit("/", 1)[-1]
        try:
            with urllib.request.urlopen(default_url, timeout=15) as r:
                data = r.read()
            songs_dir.mkdir(exist_ok=True)
            target.write_bytes(data)
            files = [target]
            print("Songs: downloaded default %s" % target.name)
        except Exception as e:
            print("Songs: default download failed (%s), using built-in melody" % e)
    songs = []
    for f in files:
        try:
            songs.append((f.stem, parse_song(f.read_text(encoding="utf-8", errors="replace"))))
            print("Songs: %d. %s" % (len(songs), ascii(f.stem)))
        except ValueError as e:
            print("Songs: SKIPPED %s: %s" % (ascii(f.name), e))
    text = render(songs, new_year_song(songs_dir / "newyear"))
    header.parent.mkdir(parents=True, exist_ok=True)
    if not header.exists() or header.read_text(encoding="utf-8") != text:
        header.write_text(text, encoding="utf-8")


Import("env")  # noqa: F821 - надає PlatformIO
root = Path(env.subst("$PROJECT_DIR"))  # noqa: F821
out_dir = root / ".pio" / "generated"
generate(root / "songs", out_dir / "songs.h", env.GetProjectOption("custom_default_song", ""))  # noqa: F821
env.Append(CPPPATH=[str(out_dir)])  # noqa: F821
