# Testplan "Auf der Waage" (P7)

Checkliste der Tests, die ein Mensch an der Waage oder im Browser macht, und
die leere Ergebnistabelle fuer jeden PR gegen `feature/local-inventory`.
Grundlage: D-01 bis D-17 und die Ergaenzungen aus N-33 (SpoolmanScale Lager
Eckpunkte v1.6, Abschnitte 11.4 und 11.5).

## Checkliste je PR

`Wer`: Chris, beide (Chris und Niko) oder Niko. `ab PR`: ab welchem PR der
Teil vorhanden ist. Tests, die noch nicht im PR enthalten sind, bleiben in der
Tabelle leer bzw. werden als "noch nicht" vermerkt.

| Nr. | Test | Erwartet | Wer | ab PR |
|---|---|---|---|---|
| D-01 | Lager einschalten ohne Karte | LS-01, nichts passiert | Chris | 3 |
| D-02 | Lager einschalten mit leerer Karte | Hinweisseite, danach aktiv, Ordner auf der Karte | Chris | 3 |
| D-03 | Neue Spule per Bambu-Tag, Etikett drucken | Spule angelegt, Etikett korrekt | Chris | 3 |
| D-04 | Neue Spule manuell, Tag verknuepfen | Spule angelegt, Tag findet sie | Chris | 3 |
| D-05 | Wiegen, danach Strom aus und an | Gewicht ist da | Chris | 3 |
| D-06 | Start ohne Karte bei aktivem Lager | LS-02, nach Einsetzen alles da | Chris | 3 |
| D-07 | Karte in die zweite Waage | LS-07, nach "Ja" alles da | beide | 3 |
| D-08 | "Erase" im Web-Installer, danach Start | Rueckfrage, Lager uebernommen | Chris | 3 |
| D-09 | Wechsel auf Spoolman und zurueck | beide Backends arbeiten, Lager unveraendert | Chris | 3 |
| D-10 | Meldungen am Display (per Testroute ausgeloest) | Text lesbar, Code sichtbar, nichts abgeschnitten | Chris | 3 |
| D-11 | "Neu aus Datenbank" nach Katalog im Browser (Chrome, Safari, Handy) | Katalog geladen, Suche geht | Chris | 4 |
| D-12 | Web: Liste, Suchen, Bearbeiten, Archiv, endgueltig loeschen | Bestaetigung nennt Spule bzw. Anzahl | Chris | 5 |
| D-13 | Web: Rechte je Gate (Hauptschalter, Einstellungen, Wartung) | Aktionen nur mit passendem Gate | Chris | 5 |
| D-14 | Export herunterladen, in Spooly einspielen | Spulen in Spooly vollstaendig | Chris | 5 |
| D-15 | Sicherung und Export-Platz einspielen | Vorschau, danach Stand wie in der Datei | Chris | 5 |
| D-16 | Zustand und "Bericht kopieren" | Werte stimmen, keine Spulendaten im Text | Chris | 5 |
| D-17 | Screens und Texte DE, EN, FR im Simulator | alles passt | Niko | 3 |
| D-18 | Frueherer Tag: auflegen, "neu anlegen" und "zurueckholen" (N-13) | Dialog nennt Spule und Datum, beide Wege funktionieren | Chris | 3 |
| D-19 | Archiv voll (N-13) | Rueckfrage, nie stillschweigendes Loeschen | Chris | 5 |
| D-20 | Erinnerung an die Sicherung am Display, nicht waehrend des Wiegens (N-19) | Hinweis ab 30 Tagen, hoechstens 1x/Monat, nie beim Wiegen | Chris | 3 |
| D-21 | Tiefschlaf wartet auf einen laufenden Stand (N-11) | Geraet schlaeft erst, wenn der Stand fertig ist | Chris | 3 |
| D-22 | Die gerade aufgelegte Spule ist im Reiter hervorgehoben (N-18) | Spule ist in der Liste markiert | Chris | 5 |
| D-23 | Browser und Display aendern dieselbe Spule (N-10) | 409/Hinweis "neu laden" bzw. Anzeige aktualisiert sich | Chris | 5 |
| D-24 | "Lager wird geladen" direkt nach dem Start (N-18) | Hinweis erscheint und verschwindet nach dem Laden | Chris | 3 |
| D-25 | Verlauf: Wägungen erscheinen in Sicherung und Export (N-08, N-12) | Wägungen stehen in history des Exports | Chris | 5 |
| D-26 | OTA-Update: vorher frischer Stand und Export-Platz (C-19) | vor dem Update neuer Stand und neuer Export-Slot | Chris | 5 |
| D-27 | Web: Lager endgueltig loeschen (Wartung) | Rueckfrage nennt Spulenzahl, danach Profil Spoolman und Karte leer | Chris | 5 |

## Automatische Berichte im PR

- Bericht von C1 (`scripts/local_device_test.py c1`) als Anhang,
- ab PR 2 zusaetzlich C2 (`scripts/local_device_test.py c2 --shelly <ip>`),
- C3 (`scripts/local_device_test.py c3`) mit HTTP-Status, Code und Logzeile,
- bei Fehlern den Text aus "Bericht kopieren" (9.2).

Das Skript schreibt den Bericht direkt als Markdown (`--out bericht.md`).

## Leere Ergebnis-Tabelle (Vorlage fuer jeden PR)

Spalte "Firmware": kurzer Hash des Branch-Commits (`git rev-parse --short HEAD`)
plus Link zum CI-Lauf (N-34). Das CI-Artefakt heisst `firmware-<env>-<hash>`.

```
| Nr.  | Firmware | Datum | Waage | Ergebnis | Bemerkung |
|------|----------|-------|-------|----------|-----------|
| D-01 |          |       |       |          |           |
| D-02 |          |       |       |          |           |
| D-03 |          |       |       |          |           |
| D-04 |          |       |       |          |           |
| D-05 |          |       |       |          |           |
| D-06 |          |       |       |          |           |
| D-07 |          |       |       |          |           |
| D-08 |          |       |       |          |           |
| D-09 |          |       |       |          |           |
| D-10 |          |       |       |          |           |
| D-11 |          |       |       |          |           |
| D-12 |          |       |       |          |           |
| D-13 |          |       |       |          |           |
| D-14 |          |       |       |          |           |
| D-15 |          |       |       |          |           |
| D-16 |          |       |       |          |           |
| D-17 |          |       |       |          |           |
| D-18 |          |       |       |          |           |
| D-19 |          |       |       |          |           |
| D-20 |          |       |       |          |           |
| D-21 |          |       |       |          |           |
| D-22 |          |       |       |          |           |
| D-23 |          |       |       |          |           |
| D-24 |          |       |       |          |           |
| D-25 |          |       |       |          |           |
| D-26 |          |       |       |          |           |
| D-27 |          |       |       |          |           |
```

Beispielzeile (Format, nicht ausfuellen):

```
| D-05 | 1a2b3c4 https://github.com/.../actions/runs/... | 16.12.2026 | Chris | ok | |
```
