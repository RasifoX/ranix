#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""genlocale.py BABEL_DIR > kernel32/locales.h

Languages and countries for the National Language Support functions, from the
Unicode CLDR as packaged by Babel (BABEL_DIR = the directory that holds the
Python package `babel`). Run by hand when the data should be renewed: the
result is part of the tree, so a build needs neither. Language identifiers are
the ones of the public [MS-LCID] document."""
import sys
import locale as pylocale
sys.path.insert(0, sys.argv[1])
from babel.core import Locale, get_global          # noqa: E402

# names with a script, where the list of Python has the same name twice or an old one
SCRIPT = {
    0x042c: 'az-Latn-AZ', 0x082c: 'az-Cyrl-AZ', 0x0443: 'uz-Latn-UZ', 0x0843: 'uz-Cyrl-UZ', 0x141a: 'bs-Latn-BA', 0x201a: 'bs-Cyrl-BA',
    0x241a: 'sr-Latn-RS', 0x281a: 'sr-Cyrl-RS', 0x181a: 'sr-Latn-BA', 0x1c1a: 'sr-Cyrl-BA', 0x2c1a: 'sr-Latn-ME', 0x301a: 'sr-Cyrl-ME',
    0x0468: 'ha-Latn-NG', 0x0450: 'mn-MN', 0x0850: 'mn-Mong-CN', 0x0c0a: 'es-ES', 0x080a: 'es-MX', 0x0804: 'zh-CN', 0x0404: 'zh-TW', 0x0c04: 'zh-HK',
    0x1004: 'zh-SG', 0x1404: 'zh-MO', 0x0414: 'nb-NO', 0x0814: 'nn-NO', 0x0409: 'en-US', 0x0809: 'en-GB', 0x041f: 'tr-TR',
    0x0440: 'ky-KG', 0x0428: 'tg-Cyrl-TJ', 0x0442: 'tk-TM', 0x0492: 'ku-Arab-IQ', 0x0846: 'pa-Arab-PK', 0x0846 + 0: 'pa-Arab-PK', 0x0859: 'sd-Arab-PK',
    0x4009: 'en-IN', 0x3c09: 'en-HK', 0x0803: 'ca-ES-valencia', 0x0455: 'my-MM', 0x0418: 'ro-RO', 0x0818: 'ro-MD', 0x0819: 'ru-MD', 0x540a: 'es-US', 0x580a: 'es-419',
}
SKIP = {0x0c1a, 0x081a, 0x040a, 0x046b, 0x086b, 0x0c6b, 0x0482, 0x0486, 0x0480, 0x0481, 0x047a, 0x0485, 0x0484, 0x045d, 0x085f, 0x0432, 0x046c, 0x0465, 0x048c, 0x085d, 0x7c67}
# languages alone: the primary language number, except these
NEUTRAL = {'zh-Hans': 0x0004, 'zh': 0x7804, 'zh-Hant': 0x7c04, 'sr': 0x7c1a, 'sr-Cyrl': 0x6c1a, 'sr-Latn': 0x701a, 'bs': 0x781a, 'bs-Latn': 0x681a, 'bs-Cyrl': 0x641a,
           'az': 0x002c, 'az-Latn': 0x782c, 'az-Cyrl': 0x742c, 'uz': 0x0043, 'uz-Latn': 0x7c43, 'uz-Cyrl': 0x7843, 'nb': 0x7c14, 'nn': 0x7814, 'no': 0x0014, 'hr': 0x001a}

ACP = {1250: 'cs hu pl hr ro sk sl sq bs bs-Latn sr-Latn tk', 1251: 'ru uk bg be mk sr sr-Cyrl kk ky mn tt tg ba sah uz-Cyrl az-Cyrl bs-Cyrl', 1253: 'el',
       1254: 'tr az az-Latn uz uz-Latn', 1255: 'he yi', 1256: 'ar fa ur ug prs ps ku pa-Arab sd-Arab', 1257: 'et lv lt', 1258: 'vi', 874: 'th', 932: 'ja', 936: 'zh zh-Hans', 949: 'ko', 950: 'zh-Hant',
       0: 'hi ta te kn ml mr gu pa bn as or ka hy ne si km lo my am ti dv sa kok bo'}
OEM = {852: 'cs hu pl hr ro sk sl sq bs bs-Latn sr-Latn tk', 866: 'ru uk bg be mk kk ky mn tt tg ba sah uz-Cyrl az-Cyrl', 855: 'sr sr-Cyrl bs-Cyrl', 737: 'el', 857: 'tr az az-Latn uz uz-Latn',
       862: 'he yi', 720: 'ar fa ur ug prs ps ku pa-Arab sd-Arab', 775: 'et lv lt', 1258: 'vi', 874: 'th', 932: 'ja', 936: 'zh zh-Hans', 949: 'ko', 950: 'zh-Hant',
       1: 'hi ta te kn ml mr gu pa bn as or ka hy ne si km lo my am ti dv sa kok bo', 437: 'en-US'}

LANG3 = dict(zip(*[iter('''af afr am amh ar ara as asm az aze ba bak be bel bg bul bn ben bo bod br bre bs bos ca cat co cos cs ces cy cym da dan de deu dv div el ell en eng es spa et est
eu eus fa fas fi fin fo fao fr fra fy fry ga gle gd gla gl glg gu guj ha hau he heb hi hin hr hrv hu hun hy hye id ind ig ibo ii iii is isl it ita iu iku ja jpn ka kat kk kaz kl kal km khm kn kan
ko kor ku kur ky kir lb ltz lo lao lt lit lv lav mi mri mk mkd ml mal mn mon mr mar ms msa mt mlt my mya nb nob ne nep nl nld nn nno no nor oc oci or ori pa pan pl pol ps pus pt por rm roh ro ron
ru rus rw kin sa san sd snd se sme si sin sk slk sl slv sq sqi sr srp sv swe sw swa ta tam te tel tg tgk th tha ti tir tk tuk tn tsn tr tur tt tat ug uig uk ukr ur urd uz uzb vi vie wo wol xh xho
yo yor zh zho zu zul so som st sot ts tso ve ven gn grn la lat om orm bi bis'''.split())] * 2))
LAND = {}
for row in '''AE ARE 971 224|AF AFG 93 3|AL ALB 355 6|AM ARM 374 7|AR ARG 54 11|AT AUT 43 14|AU AUS 61 12|AZ AZE 994 5|BA BIH 387 25|BD BGD 880 23|BE BEL 32 21|BG BGR 359 35|BH BHR 973 17|BN BRN 673 37
BO BOL 591 26|BR BRA 55 32|BY BLR 375 29|BZ BLZ 501 24|CA CAN 1 39|CH CHE 41 223|CL CHL 56 46|CN CHN 86 45|CO COL 57 51|CR CRI 506 54|CY CYP 357 59|CZ CZE 420 75|DE DEU 49 94|DK DNK 45 61
DO DOM 1 65|DZ DZA 213 4|EC ECU 593 66|EE EST 372 70|EG EGY 20 67|ES ESP 34 217|ET ETH 251 73|FI FIN 358 77|FO FRO 298 81|FR FRA 33 84|GB GBR 44 242|GE GEO 995 88|GL GRL 299 93|GR GRC 30 98
GT GTM 502 99|HK HKG 852 104|HN HND 504 106|HR HRV 385 108|HU HUN 36 109|ID IDN 62 111|IE IRL 353 68|IL ISR 972 117|IN IND 91 113|IQ IRQ 964 121|IR IRN 98 116|IS ISL 354 110|IT ITA 39 118
JM JAM 1 124|JO JOR 962 126|JP JPN 81 122|KE KEN 254 129|KG KGZ 996 130|KH KHM 855 40|KR KOR 82 134|KW KWT 965 136|KZ KAZ 7 137|LA LAO 856 138|LB LBN 961 139|LI LIE 423 145|LK LKA 94 42|LT LTU 370 141
LU LUX 352 147|LV LVA 371 140|LY LBY 218 148|MA MAR 212 159|MC MCO 377 158|MD MDA 373 152|ME MNE 382 270|MK MKD 389 19618|MM MMR 95 27|MN MNG 976 154|MO MAC 853 151|MT MLT 356 163|MV MDV 960 165
MX MEX 52 166|MY MYS 60 167|NG NGA 234 175|NI NIC 505 182|NL NLD 31 176|NO NOR 47 177|NP NPL 977 178|NZ NZL 64 183|OM OMN 968 164|PA PAN 507 192|PE PER 51 187|PH PHL 63 201|PK PAK 92 190|PL POL 48 191
PR PRI 1 202|PT PRT 351 193|PY PRY 595 185|QA QAT 974 197|RO ROU 40 200|RS SRB 381 271|RU RUS 7 203|RW RWA 250 204|SA SAU 966 205|SE SWE 46 221|SG SGP 65 215|SI SVN 386 212|SK SVK 421 143
SN SEN 221 210|SV SLV 503 72|SY SYR 963 222|TH THA 66 227|TJ TJK 992 228|TM TKM 993 238|TN TUN 216 234|TR TUR 90 235|TT TTO 1 225|TW TWN 886 237|UA UKR 380 241|US USA 1 244|UY URY 598 246
UZ UZB 998 247|VE VEN 58 249|VN VNM 84 251|YE YEM 967 261|ZA ZAF 27 209|ZW ZWE 263 264'''.replace('\n', '|').split('|'):
    a, b, c, d = row.split()
    LAND[a] = (b, int(c), int(d))

FIELDS = ['name', 'parent', 'lang2', 'lang3', 'land2', 'land3', 'englang', 'natlang', 'england', 'natland', 'decimal', 'thousand', 'grouping', 'list', 'currency', 'intl', 'engcurr', 'natcurr',
          'mondec', 'monthou', 'mongroup', 'shortdate', 'longdate', 'yearmonth', 'monthday', 'shorttime', 'longtime', 'am', 'pm', 'digits', 'percent', 'permille', 'nan', 'inf', 'plus', 'minus',
          'days', 'abbrdays', 'shortdays', 'months', 'abbrmonths', 'genmonths', 'abbrgenmonths', 'scripts']


def picture(p, date):
    """a CLDR pattern in the letters of the Windows formats"""
    p = getattr(p, 'pattern', p)
    out, i = '', 0
    while i < len(p):
        c = p[i]
        if c == "'":
            j = p.index("'", i + 1)
            out += p[i:j + 1]
            i = j + 1
            continue
        j = i
        while j < len(p) and p[j] == c:
            j += 1
        n = j - i
        if c == 'y': out += 'yyyy' if date else 'yy'
        elif c in 'ML': out += 'M' * n
        elif c == 'd': out += 'd' * min(n, 2)
        elif c in 'Ec': out += 'dddd' if n >= 4 else 'ddd'
        elif c == 'G': out += 'gg'
        elif c in 'aB': out += 'tt'
        elif c in 'zvVB': pass
        elif c == 'K': out += 'h' * n
        elif c == 'k': out += 'H' * n
        else: out += c * n
        i = j
    return ' '.join(out.replace('\u202f', ' ').replace('\u200f', '').replace('\u200e', '').replace('\u061c', '').split(' ')).strip()


def grouping(p):
    p = p.pattern.split(';')[0]
    body = ''.join(c for c in p if c in '#0,.').split('.')[0]
    parts = body.split(',')[1:]
    if not parts: return '0;0'
    if len(parts) == 1: return '%d;0' % len(parts[0])
    return '%d;%d;0' % (len(parts[-1]), len(parts[-2]))


def skeleton(l, names, fallback):
    d = l._data['datetime_skeletons']
    for n in names:
        if n in d: return d[n]
    return fallback


def table(tag, lcid, neutral):
    parts = tag.split('-')
    variant = parts[2] if len(parts) > 2 and len(parts[2]) > 4 else None
    lang, script, land = parts[0], None, None
    for p in parts[1:]:
        if len(p) == 4: script = p
        elif len(p) in (2, 3): land = p
    likely = get_global('likely_subtags')
    full = likely.get('_'.join(x for x in (lang, script) if x)) or likely.get(lang) or ''
    where = land
    if not where or where == '419':
        where = next((x for x in full.split('_') if len(x) == 2 and x.isupper()), None) or 'US'
    if script is None and '_' in full: like = [x for x in full.split('_') if len(x) == 4]
    else: like = []
    l = None
    for t in ((lang, land or where, script), (lang, land or where, None), (lang, None, script), (lang, None, None)):
        try:
            l = Locale(t[0], t[1], t[2])
            l._data
            break
        except Exception:
            l = None
    if l is None: return None
    en = Locale('en')
    f = {}
    f['name'] = tag
    f['parent'] = '' if neutral and '-' not in tag else ('-'.join(parts[:-1]) if not (tag.startswith('zh-') and land) else ('zh-Hant' if land in ('TW', 'HK', 'MO') else 'zh-Hans'))
    if neutral and '-' in tag: f['parent'] = lang
    f['lang2'], f['lang3'] = lang, LANG3.get(lang, lang)
    f['land2'], f['land3'] = where, LAND.get(where, (where, 0, 0))[0]
    f['englang'] = en.languages.get(lang, lang) + (' (%s)' % en.scripts.get(script, script) if script else '')
    f['natlang'] = l.languages.get(lang, f['englang'])
    f['england'] = en.territories.get(land if land == '419' else where, where)
    f['natland'] = l.territories.get(land if land == '419' else where, f['england'])
    s = l.number_symbols
    f['decimal'], f['thousand'] = s.get('decimal', '.'), s.get('group', ',').replace('\u202f', '\u00a0')
    f['grouping'] = grouping(l.decimal_formats[None])
    f['list'] = ';' if f['decimal'] == ',' else ','
    cur = [c[0] for c in get_global('territory_currencies').get(where, []) if c[2] is None and c[3]]
    cur = cur[0] if cur else 'USD'
    f['intl'] = cur
    sym = l.currency_symbols.get(cur, cur)
    f['currency'] = {'USD': '$', 'JPY': '\u00a5', 'CNY': '\u00a5', 'CAD': '$', 'AUD': '$', 'NZD': '$', 'MXN': '$', 'HKD': 'HK$', 'TWD': 'NT$', 'BRL': 'R$'}.get(cur, sym) if len(sym) > 1 else sym
    f['engcurr'] = en.currencies.get(cur, cur)
    f['natcurr'] = l.currencies.get(cur, cur)
    f['mondec'], f['monthou'] = s.get('currencyDecimal', f['decimal']), s.get('currencyGroup', f['thousand']).replace('\u202f', '\u00a0')
    std = l.currency_formats['standard']
    f['mongroup'] = grouping(std)
    df, tf = l.date_formats, l.time_formats
    f['shortdate'], f['longdate'] = picture(df['short'], True), picture(df['full'], True)
    f['yearmonth'] = picture(skeleton(l, ['yMMMM'], 'MMMM y'), True)
    md = picture(skeleton(l, ['MMMMd', 'MMMd'], 'd MMMM'), True)
    f['monthday'] = md if 'MMMM' in md else md.replace('MMM', 'MMMM')
    f['shorttime'], f['longtime'] = picture(tf['short'], False), picture(tf['medium'], False)
    dp = l.day_periods['format'].get('wide') or l.day_periods['format'].get('abbreviated')
    f['am'], f['pm'] = dp.get('am', 'AM'), dp.get('pm', 'PM')
    f['digits'] = {'arab': '\u0660\u0661\u0662\u0663\u0664\u0665\u0666\u0667\u0668\u0669', 'arabext': '\u06f0\u06f1\u06f2\u06f3\u06f4\u06f5\u06f6\u06f7\u06f8\u06f9'}.get(
        'arab' if lang == 'ar' and where not in ('DZ', 'MA', 'TN', 'LY') else 'arabext' if lang in ('fa', 'ps', 'ur') else '', '0123456789')
    f['percent'], f['permille'] = s.get('percentSign', '%'), s.get('perMille', '\u2030')
    f['nan'], f['inf'] = s.get('nan', 'NaN'), s.get('infinity', '\u221e')
    f['plus'], f['minus'] = '+', '-'

    def names(d, ctx, width, keys):
        for c in (ctx, 'format', 'stand-alone'):
            for w in (width, 'abbreviated', 'wide'):
                try:
                    v = [str(d[c][w][k]) for k in keys]
                    if all(v): return v
                except Exception:
                    pass
        return [str(k) for k in keys]
    week = [6, 0, 1, 2, 3, 4, 5]            # Sunday first
    year = range(1, 13)
    f['days'] = '\1'.join(names(l.days, 'stand-alone', 'wide', week))
    f['abbrdays'] = '\1'.join(names(l.days, 'stand-alone', 'abbreviated', week))
    f['shortdays'] = '\1'.join(names(l.days, 'stand-alone', 'short', week))
    f['months'] = '\1'.join(names(l.months, 'stand-alone', 'wide', year))
    f['abbrmonths'] = '\1'.join(names(l.months, 'stand-alone', 'abbreviated', year))
    g = '\1'.join(names(l.months, 'format', 'wide', year))
    f['genmonths'] = g if g != f['months'] else ''
    g = '\1'.join(names(l.months, 'format', 'abbreviated', year))
    f['abbrgenmonths'] = g if g != f['abbrmonths'] else ''
    f['scripts'] = (script or (like[0] if like else 'Latn')) + ';'

    def page(t, default):
        for key in (tag, lang + '-' + script if script else lang, lang + '-' + like[0] if like else lang, lang):
            for k, v in t.items():
                if key in v.split(): return k
        return default
    pat = std.pattern.split(';')[0]
    before = pat.index('\u00a4') < pat.index('0')
    space = '\u00a0' in pat or ' ' in pat
    pp = l.percent_formats[None].pattern
    pbefore, pspace = '%' in pp and pp.index('%') < pp.index('0'), '\u00a0' in pp or ' ' in pp
    digits = get_global('currency_fractions').get(cur, get_global('currency_fractions').get('DEFAULT', (2,)))[0] if get_global('currency_fractions') else 2
    if len(set(std.pattern) & {'#'}) == 0: digits = 2
    num = {'lcid': lcid, 'neutral': int(neutral), 'acp': page(ACP, 1252), 'oem': page(OEM, 850), 'geo': LAND.get(where, (0, 0, 0))[2], 'phone': LAND.get(where, (0, 0, 0))[1],
           'digits_after': 2, 'curdigits': digits, 'poscur': (2 if space else 0) if before else (3 if space else 1), 'negcur': (9 if space else 1) if before else (8 if space else 5),
           'pospct': (3 if pspace else 2) if pbefore else (0 if pspace else 1), 'negpct': (7 if pspace else 2) if pbefore else (0 if pspace else 1),
           'firstday': l.first_week_day, 'firstweek': {1: 0, 4: 2}.get(l.min_week_days, 0), 'measure': int(where in ('US', 'LR', 'MM')), 'rtl': int(l.text_direction == 'rtl')}
    return f, num


rows = {}
for lcid, name in pylocale.windows_locale.items():
    if lcid in SKIP or lcid in SCRIPT: continue
    rows[lcid] = name.replace('_', '-')
rows.update(SCRIPT)
neutral = {}
for name in list(rows.values()):
    lang = name.split('-')[0]
    neutral.setdefault(lang, min(k for k, v in rows.items() if v.split('-')[0] == lang) & 0x3ff)
neutral.update(NEUTRAL)

pool, where_ = '', {}
out = []
seen = set()
for lcid, name in sorted(list(rows.items()) + [(v, k) for k, v in neutral.items()]):
    t = table(name, lcid, name in neutral)
    if t is None:
        print('no data for %s' % name, file=sys.stderr)
        continue
    if name in seen: continue
    seen.add(name)
    f, num = t
    at = []
    for k in FIELDS:
        s = f[k]
        if s not in where_:
            where_[s] = len(pool.encode())
            pool += s + '\0'
        at.append(where_[s])
    out.append((name, num, at))
out.sort(key=lambda r: r[0].lower())

print('/* SPDX-License-Identifier: EUPL-1.2 AND Unicode-3.0 */')
print('/* made by tools/genlocale.py from the Unicode CLDR (see NOTICE); do not edit */')
print('enum { %s, L_FIELDS };' % ', '.join('L_' + k.upper() for k in FIELDS))
nums = list(out[0][1])
print('struct locale { %s DWORD s[L_FIELDS]; };' % ' '.join('%s %s;' % ('WORD' if k in ('lcid', 'acp', 'oem', 'geo', 'phone') else 'BYTE', k) for k in nums))
print('static const char locale_pool[] =')
data = pool.encode()
line = ''
prev = False
for b in data:
    if 32 <= b < 127 and chr(b) not in '"\\?' and not (prev and chr(b).isdigit()): line += chr(b); prev = False
    else: line += '\\%o' % b if prev is False and False else '\\%03o' % b; prev = False
    if len(line) > 200:
        print('\t"%s"' % line)
        line = ''
print('\t"%s";' % line)
print('static const struct locale locales[] = {        /* by name, without case */')
for name, num, at in out:
    print('\t{ %s, { %s } }, /* %s */' % (', '.join(hex(num[k]) if k == 'lcid' else str(num[k]) for k in nums), ', '.join(map(str, at)), name))
print('};')
print('%d locales, %d bytes of strings' % (len(out), len(data)), file=sys.stderr)
