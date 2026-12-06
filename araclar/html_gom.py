#!/usr/bin/env python3
"""ag/arayuz.html ve ag/varlik/apple-touch-icon.png dosyalarını ag/source/arayuz_html.h
içine C dizisi olarak gömer. arayuz.html'i değiştirdikten sonra çalıştır:
    python3 araclar/html_gom.py"""
import pathlib

kok = pathlib.Path(__file__).resolve().parent.parent


def dizi(ad, veri):
    satirlar = []
    for i in range(0, len(veri), 20):
        satirlar.append("    " + ", ".join(f"0x{b:02x}" for b in veri[i:i + 20]) + ",")
    return (f"static const char {ad}[] = {{\n" + "\n".join(satirlar) + "\n};\n"
            f"#define {ad}_BOYUT ((size_t){len(veri)})\n")


html = (kok / "ag" / "arayuz.html").read_bytes()
ikon = (kok / "ag" / "varlik" / "apple-touch-icon.png").read_bytes()
cikti = (
    "// Otomatik üretildi: araclar/html_gom.py — elle düzenleme, arayuz.html'i düzenle.\n"
    "#pragma once\n"
    "#include <stddef.h>\n"
    + dizi("ARAYUZ_HTML", html)
    + "// iPhone/iPad ana ekran simgesi (180×180 PNG)\n"
    + dizi("ARAYUZ_IKON", ikon)
)
(kok / "ag" / "source" / "arayuz_html.h").write_text(cikti)
print(f"arayuz_html.h yazıldı (sayfa {len(html)} bayt, simge {len(ikon)} bayt)")
