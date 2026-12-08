#!/usr/bin/env python3
"""The world map's assets (Stats' "Sanatçı dünya haritası", docs/DEVELOPMENT.md 3.94) from Natural Earth.

    python tools/worldmap.py <ne_110m_admin_0_countries.geojson> <ne_50m_admin_0_countries.geojson> [assets dir]

Natural Earth (https://www.naturalearthdata.com, public domain) publishes the admin-0 countries as GeoJSON in the
nvkelso/natural-earth-vector repository (geojson/ne_110m_admin_0_countries.geojson and the 50m one). Writes:

  maps/world.bin      the 1:110m shapes, Antarctica left out, plus the countries only the 1:50m set has (Malta,
                      Singapore, Barbados...) as a point each. Little-endian, unsigned LEB128 varints ("uv"), zigzag
                      signed varints ("sv"):
                        "STWM" 1 (version byte)  uv units-per-degree  uv country count
                        per country: 2 bytes ISO 3166-1 alpha-2 ("--" = a shape with no code: neutral land)
                                     sv label lon, sv label lat (units: Natural Earth's label point)
                                     uv ring count (0 = only a point, at the label point)
                                     per ring: uv point count, then sv lon, sv lat of the first point and the
                                               differences to the previous point for the others
                      Rings are closed implicitly; holes are drawn by the even-odd rule.
  maps/countries.tsv  the countries' names in the UI languages (Natural Earth's NAME_XX, a few shortened below;
                      Chinese from CLDR, see cldr_name()): code, then tr en de es fr pt ru uk id ja ko zh,
                      tab-separated, UTF-8, a header line first.
"""
import ctypes
import json
import os
import sys

UNITS = 100   # per degree: 0.01 deg (~1 km), far below what 1:110m resolves
LANGS = ['tr', 'en', 'de', 'es', 'fr', 'pt', 'ru', 'uk', 'id', 'ja', 'ko', 'zh']
SKIP = {'AQ'}  # Antarctica: no artists, and a band of white across the bottom of the map

# Common short names where Natural Earth gives the formal one (only the languages listed change).
SHORT = {
    'US': {'tr': 'ABD', 'en': 'United States', 'uk': 'США', 'ja': 'アメリカ'},
    'CN': {'tr': 'Çin', 'en': 'China', 'de': 'China', 'fr': 'Chine', 'ru': 'Китай', 'uk': 'Китай', 'id': 'Tiongkok',
           'ja': '中国', 'ko': '중국'},
    'TW': {'tr': 'Tayvan', 'de': 'Taiwan', 'es': 'Taiwán', 'uk': 'Тайвань', 'ja': '台湾', 'ko': '대만'},
    'ZA': {'tr': 'Güney Afrika', 'uk': 'Південна Африка', 'ja': '南アフリカ', 'ko': '남아프리카 공화국'},
    'KP': {'ru': 'Северная Корея', 'uk': 'Північна Корея', 'ja': '北朝鮮', 'ko': '북한'},
    'KR': {'ru': 'Южная Корея', 'ja': '韓国', 'ko': '한국'},
    'CZ': {'tr': 'Çekya', 'en': 'Czechia', 'es': 'Chequia', 'id': 'Ceko'},
    'XK': {'ru': 'Косово', 'ja': 'コソボ'},
    'MK': {'id': 'Makedonia Utara'},
    'FM': {'en': 'Micronesia'},
    'CD': {'en': 'DR Congo'},
    'EH': {'zh': '西撒哈拉'},
    'HK': {'zh': '香港'},
    'MO': {'zh': '澳门'},
    'PS': {'zh': '巴勒斯坦'},
}
# Natural Earth's NAME_ZH is mostly the formal name (中华人民共和国...): Chinese comes from CLDR's zh-CN territory names
# instead, read from the ICU Windows has (icu.dll), NAME_ZH where that is missing (other systems, or no CLDR name).
CLDR = {'zh': b'zh_CN'}


def cldr_name(lang, code):
    if lang not in CLDR or not code or os.name != 'nt':
        return ''
    try:
        f = ctypes.CDLL('icu.dll').uloc_getDisplayCountry
    except OSError:
        return ''
    f.restype = ctypes.c_int32
    f.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_wchar_p, ctypes.c_int32, ctypes.POINTER(ctypes.c_int)]
    buf, err = ctypes.create_unicode_buffer(128), ctypes.c_int(0)
    f(('und_' + code).encode('ascii'), CLDR[lang], buf, 128, ctypes.byref(err))
    return buf.value if err.value <= 0 and buf.value != code else ''


def uv(n, out):
    assert n >= 0
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return


def sv(n, out):
    uv((n << 1) ^ (n >> 63) if n < 0 else n << 1, out)


def q(v):
    return int(round(v * UNITS))


def rings_of(geometry):
    polys = geometry['coordinates'] if geometry['type'] == 'MultiPolygon' else [geometry['coordinates']]
    for poly in polys:
        for ring in poly:
            pts = []
            for lon, lat in ring:
                p = (q(lon), q(lat))
                if not pts or pts[-1] != p:
                    pts.append(p)
            if len(pts) > 1 and pts[0] == pts[-1]:
                pts.pop()   # GeoJSON repeats the first point; rings are closed implicitly
            if len(pts) >= 3:
                yield pts


def code_of(props):
    code = props.get('ISO_A2_EH') or ''
    return code if len(code) == 2 and code.isalpha() else ''


def names_of(props, code):
    names = {lang: (cldr_name(lang, code) or props.get('NAME_' + lang.upper()) or props.get('NAME') or '').strip()
             for lang in LANGS}
    names.update(SHORT.get(code, {}))
    return names


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    small = json.load(open(sys.argv[1], encoding='utf-8'))['features']
    large = json.load(open(sys.argv[2], encoding='utf-8'))['features']
    assets = sys.argv[3] if len(sys.argv) > 3 else os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'assets')

    countries = []   # (code, label, rings)
    names = {}
    for f in small:
        p = f['properties']
        code = code_of(p)
        if code in SKIP:
            continue
        countries.append((code, (q(p['LABEL_X']), q(p['LABEL_Y'])), list(rings_of(f['geometry']))))
        if code:
            names.setdefault(code, names_of(p, code))
    shaped = {c for c, _, _ in countries if c}
    # The countries 1:110m leaves out: a point each (the main entry of a code: its home part).
    points = {}
    for f in large:
        p = f['properties']
        code = code_of(p)
        if not code or code in SKIP or code in shaped:
            continue
        if code not in points or p.get('HOMEPART') == 1:
            points[code] = (q(p['LABEL_X']), q(p['LABEL_Y']))
            names[code] = names_of(p, code)
    for code in sorted(points):
        countries.append((code, points[code], []))

    out = bytearray(b'STWM\x01')
    uv(UNITS, out)
    uv(len(countries), out)
    npts = 0
    for code, label, rings in countries:
        out += (code or '--').encode('ascii')
        sv(label[0], out)
        sv(label[1], out)
        uv(len(rings), out)
        for ring in rings:
            uv(len(ring), out)
            px, py = 0, 0
            for x, y in ring:
                sv(x - px, out)
                sv(y - py, out)
                px, py = x, y
            npts += len(ring)
    os.makedirs(os.path.join(assets, 'maps'), exist_ok=True)
    with open(os.path.join(assets, 'maps', 'world.bin'), 'wb') as fh:
        fh.write(out)
    with open(os.path.join(assets, 'maps', 'countries.tsv'), 'w', encoding='utf-8', newline='\n') as fh:
        fh.write('\t'.join(['code'] + LANGS) + '\n')
        for code in sorted(names):
            fh.write('\t'.join([code] + [names[code][lang].replace('\t', ' ') for lang in LANGS]) + '\n')
    print(f'{len(countries)} countries ({len(shaped)} shapes, {len(points)} points), {npts} points, '
          f'world.bin {len(out)} bytes, {len(names)} names')
    return 0


if __name__ == '__main__':
    sys.exit(main())
