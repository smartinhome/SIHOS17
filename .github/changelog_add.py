# Dopisuje wersje do docs/changelog.json (lista zmian na stronie sklepu).
# Uzycie: python3 .github/changelog_add.py <tag> "<tytul commita>"
# Kategoria wg tytulu; mozna ja potem poprawic recznie w pliku.
import datetime
import json
import sys
import zoneinfo

PLIK = 'docs/changelog.json'
STAB = ('strażnik', 'awaryjn', 'zawiesz', 'naprawa', 'odzysk', 'odbudow', 'stabiln')

tag, opis = sys.argv[1], sys.argv[2].strip()
with open(PLIK, encoding='utf-8') as f:
    j = json.load(f)
if any(w.get('v') == tag for w in j['wersje']):
    print(f'{tag} juz jest na liscie')
    sys.exit(0)

t = opis.lower()
if t.startswith('poprawk') or 'poprawka' in t:
    kat = 'Poprawka'
elif any(k in t for k in STAB):
    kat = 'Stabilność'
else:
    kat = 'Nowość'

teraz = datetime.datetime.now(zoneinfo.ZoneInfo('Europe/Warsaw'))
j['wersje'].insert(0, {'v': tag, 'data': teraz.strftime('%Y-%m-%d'),
                       'godz': teraz.strftime('%H:%M'), 'kat': kat, 'opis': opis})
with open(PLIK, 'w', encoding='utf-8', newline='\n') as f:
    f.write(json.dumps(j, ensure_ascii=False, indent=1) + '\n')
print(f'dopisano {tag}: [{kat}] {opis}')
