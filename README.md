# Bluetooth2HID

Eine Bluetooth-zu-USB-HID-Bridge für das **Waveshare RP2350B-Plus-W**. Das
Board verbindet sich mit Bluetooth-Classic- und BLE-Tastaturen und -Mäusen
und stellt deren Eingaben am PC über USB als Tastatur und Maus bereit.

## Funktionsumfang und Grenzen

- Bis zu drei Bluetooth-HID-Geräte gleichzeitig, auch gemischt über Classic
  und BLE. Tastatur- und
  Maustastenzustände werden zusammengeführt und bei einer Trennung
  freigegeben.
- Standard-Tastaturtasten einschließlich Modifier, relative Mausbewegung,
  drei Maustasten und vertikales Scrollrad. Die Verarbeitung verwendet den
  HID-Report-Deskriptor des jeweiligen Bluetooth-Geräts.
- Maximal sechs gleichzeitig gedrückte normale Tasten insgesamt; bei mehr
  Tasten wird der HID-Rollover-Fehler an den PC gesendet. Das Tastaturlayout
  wird am PC eingestellt.
- Medientasten, zusätzliche Maustasten, horizontales Scrollen, Gamepads und
  Tastatur-LEDs werden nicht übertragen. Geräte mit nicht unterstützten oder
  fehlerhaften HID-Deskriptoren funktionieren möglicherweise nicht.
- Während der Kopplungsfreigabe wechseln sich Classic-Inquiry und BLE-Scan
  ab. Neue BLE-Geräte müssen den
  HID-Service oder eine HID-Appearance bewerben. Gespeicherte Classic-Geräte
  werden direkt wiederverbunden; BLE-Geräte müssen zur Wiederverbindung
  werben. Gerichtete BLE-Werbung wird anhand gespeicherter Identitäten
  aufgelöst. Die Bridge akzeptiert auch eingehende Classic-HID-Verbindungen.
- Proprietäre 2,4-GHz-Dongles werden nicht unterstützt.

**Sicherheit:** Neue Geräte können nur während der ausdrücklich aktivierten,
auf zwei Minuten begrenzten Kopplungsfreigabe gekoppelt werden. In diesem
Zeitraum können passende Geräte in Reichweite Verbindungen aufbauen und
Eingaben am PC erzeugen; es gibt keine manuelle Geräteauswahl. Gespeicherte
Geräte dürfen sich auch außerhalb dieses Zeitraums wieder verbinden.
BLE-Just-Works-Pairing wird ohne Bestätigung akzeptiert
und schützt nicht vor aktiven Angriffen. Für ältere Geräte erlaubt die Bridge
auch BLE Legacy Pairing; dessen Schutz ist schwächer als bei LE Secure
Connections. Das Board nur in einer kontrollierten Umgebung betreiben.

## Voraussetzungen

- Waveshare RP2350B-Plus-W mit Raspberry Pi Radio Module 2 und 16 MB Flash.
  Andere Pico-Boards haben andere Funk-Pins und benötigen eine angepasste
  Board-Konfiguration.
- USB-C-**Datenkabel** zum PC.
- PlatformIO Core oder PlatformIO für VS Code.
- Optional: SSD1306-I²C-OLED mit 128 × 32 Pixeln und Adresse `0x3C` sowie
  ein Schließertaster. Ohne diese ist die Steuerung über USB-Serial möglich.

Der Standard-Build verwendet das Pico SDK und BTstack. Die Board-Konfiguration
verwendet für das Funkmodul GPIO36 (Enable), GPIO37 (Daten/IRQ), GPIO38
(Chip-Select) und GPIO39 (Clock).

## OLED und Taster anschließen

Die folgende Belegung gilt für das RP2350B-Plus-W entsprechend dem
[Waveshare-Pinout](https://www.waveshare.com/w/upload/4/41/RP2350B-Plus-W-details-inter.png).
Vor dem Verdrahten USB abziehen und die Beschriftung des eigenen Boards und
Displays kontrollieren; Pin-Nummern beziehen sich auf die Board-Kontakte.

| Anschluss | Board |
|---|---|
| OLED VCC | 3V3(OUT), Pin 36 |
| OLED GND | GND, z. B. Pin 8 |
| OLED SDA | GP4 / I2C0 SDA, Pin 6 |
| OLED SCL | GP5 / I2C0 SCL, Pin 7 |
| Taster | GP6, Pin 9, gegen GND |

Die Firmware aktiviert einen internen Pull-up am Taster. Das Display und die
I²C-Pull-ups müssen mit **3,3 V** arbeiten; niemals 5-V-Signale an GPIOs
anschließen. Falls auf dem OLED-Modul keine passenden I²C-Pull-ups vorhanden
sind, SDA und SCL jeweils über etwa 4,7 kΩ an 3,3 V anschließen. Andere
Display-Controller, Abmessungen oder Adressen werden nicht unterstützt.
Ein fehlendes oder nicht antwortendes OLED wird im seriellen Monitor gemeldet
und periodisch erneut angesprochen; USB und Bluetooth bleiben bedienbar.

## Bedienung

Aktionen werden nach Entprellung ausgelöst. Neben dem
externen Taster (GP6) wirkt auch die **BOOT-Taste** des Boards identisch;
beim Einstecken des USB-Kabels darf sie nicht gedrückt sein (BOOTSEL-Modus).

| Tastendauer | Aktion |
|---|---|
| unter 0,5 Sekunden | OK beim Loslassen / Menüpunkt auswählen |
| ab 0,5 Sekunden | nächster Menüpunkt, direkt während des Haltens (genau einmal) |

Zurück geht es ausschließlich über den Menüpunkt `ZURUECK` oder die jeweilige
Nein-Auswahl. Ein langer Tastendruck löst keine Zurück-Aktion aus.

Im Menü `KOPPELN` kurz bestätigen: Das OLED bleibt auf einer eigenen Pairing-
Ansicht mit Suchstatus und Restzeit. Ein kurzer Druck stoppt die Suche. Die
Bridge sucht bis zu 120 Sekunden nach neuen Geräten. Jedes gefundene neue Gerät
wird mit seiner Adresse angezeigt und
verbindet sich nur nach Bestätigung (kurz = Ja; seriell `no` = Nein,
30 Sekunden ohne Eingabe = Nein; seriell auch `yes`). Es gibt keine
Autokopplung neuer Geräte. `PAIR STOPPEN` beendet die Freigabe früher.
Schon gespeicherte Geräte verbinden sich jederzeit automatisch. Zum Löschen
`ALLE ENTKOPPELN` wählen, mit einem 2-Sekunden-Druck `JA` auswählen und kurz
bestätigen. Standard ist `NEIN`. Dabei werden alle Geräte getrennt und alle
gespeicherten Classic- und BLE-Bonds gelöscht; bei einem Timeout wird das
Löschen abgebrochen und ein Fehler angezeigt. Anschließend die Kopplung
gegebenenfalls auch auf den Geräten selbst entfernen.

Bei einer numerischen Bestätigungsanfrage den Code mit dem Gerät vergleichen:
kurz drücken bedeutet Ja; für Nein `no` über die serielle Konsole eingeben.
Muss eine PIN eingegeben werden, ist weiterhin der serielle Monitor erforderlich. Die
Die Startseite zeigt ausschließlich die Anzahl verbundener HID-Geräte als
große, mittig ausgerichtete Zahl.
Der Bildinhalt bewegt sich zum Einbrennschutz minütlich um einen Pixel
entlang eines Quadrats mit maximal zwei Pixeln Abstand vom Mittelpunkt. Das
reduziert statische Belastung, verhindert Einbrennen aber nicht vollständig.

## Bauen und flashen

```powershell
pio run -e rp2350b-plus-w
pio run -e rp2350b-plus-w -t upload
```

Zum Flashen des aktuell laufenden Builds zunächst das Board in den
**BOOTSEL-Modus** versetzen: BOOTSEL gedrückt halten, das Board per USB
verbinden und BOOTSEL anschließend loslassen. Das Laufwerk `RP2350` erscheint.
Alternativ kann bei laufender Bridge der Befehl `bootsel` über den seriellen
Monitor gesendet werden.
Danach entweder den Upload-Befehl ausführen oder die erzeugte
`.pio\build\rp2350b-plus-w\firmware.uf2` auf das Laufwerk kopieren. Das Board
startet nach dem Flashen neu. Dabei wird die vorhandene Firmware ersetzt.

Die USB-Verbindung meldet sich anschließend als Tastatur, Maus und serieller
Anschluss. Die COM-Port-Nummer kann sich beim Neustart ändern.

## Koppeln und Testen

1. Das Board mit dem PC verbinden und den seriellen Monitor mit **115200 Baud**
   öffnen, zum Beispiel:

   ```powershell
   pio device list
   pio device monitor -p COM9 -b 115200
   ```

   `COM9` durch den tatsächlich angezeigten Port ersetzen. Der Monitor muss
   Zeilen senden können; falls erforderlich, eine Terminal-App verwenden.
2. `status` senden. Die Ausgabe sollte `Bluetooth: ready` und
   `USB: mounted` melden.
3. Im OLED-Menü `KOPPELN` auswählen oder im Monitor `pair` senden. Dann die
   Bluetooth-Classic- oder BLE-Tastatur oder -Maus in den Pairing-Modus versetzen.
   Die Bridge sucht während der Freigabe und meldet Verbindung und HID-Deskriptor im
   Monitor. Geräte, die bereits anderweitig verbunden sind, müssen eventuell
   zunächst dort getrennt werden.
4. Bei einer Aufforderung den angezeigten sechsstelligen Code auf der
   Bluetooth-Tastatur eingeben und mit Enter bestätigen. Bei einer
   Bestätigungsanfrage den Code prüfen und `yes` oder `no` über den Monitor
   senden. Falls ein Gerät eine PIN verlangt, `pin CODE` im Monitor senden;
   bei älteren Tastaturen denselben Code zusätzlich auf der Tastatur eingeben
   und mit Enter bestätigen.
5. Für weitere Geräte den Pairing-Modus nacheinander aktivieren. Vorhandene
   Verbindungen bleiben dabei bestehen, solange freie Plätze verfügbar sind.

Serielle Befehle: `status`, `pair`, `pair off`, `unpair` (danach zur
Bestätigung `delete yes`), `yes`, `no`, `pin CODE` und `bootsel`.
Die Löschbestätigung über `delete yes` ist nur nach `unpair` oder bei
geöffnetem Bestätigungsmenü gültig.

Classic-Link-Keys und BLE-Bonding-Daten werden im Flash gespeichert. Bei
einer Trennung sucht die Bridge erneut; Classic-Geräte können auch selbst
eine Wiederverbindung initiieren. Wenn Pairing oder Wiederverbindung scheitert,
Fehlermeldungen im Monitor beachten und die Kopplung gegebenenfalls auf der
Tastatur zurücksetzen.
`status` zeigt außerdem die gespeicherte Bond-Anzahl je Transport; nach einem
erfolgreichen Pairing meldet der Monitor, ob der Classic-Link-Key vorhanden
ist beziehungsweise wie viele BLE-Bonds gespeichert sind.

## Tests

Die geräteunabhängige Logik für zusammengeführte Tastatur- und Maustasten
lässt sich mit einem C++11-Compiler testen:

```powershell
g++ -std=c++11 -I include test\test_bridge_state.cpp -o bridge-state-test.exe
.\bridge-state-test.exe
g++ -std=c++11 -I include test\test_bridge_controls.cpp -o bridge-controls-test.exe
.\bridge-controls-test.exe
```

Ein erfolgreicher Build und diese Tests ersetzen keinen Praxistest mit den
konkreten Bluetooth-Geräten, insbesondere nicht für deren Pairing-Verfahren
und HID-Report-Deskriptoren.

## Lizenzen der Abhängigkeiten

Das Projekt steht unter der in [LICENSE](LICENSE) enthaltenen GPLv3. Das Pico
SDK, TinyUSB und BTstack besitzen eigene Lizenzbedingungen. Für BTstack auf
dem Raspberry Pi Radio Module 2 gelten insbesondere die Bedingungen der
[Raspberry-Pi-BTstack-Lizenz](https://github.com/raspberrypi/pico-sdk/blob/master/src/rp2_common/pico_btstack/LICENSE.RP);
eine Weitergabe oder Nutzung außerhalb ihres Geltungsbereichs muss gesondert
geprüft werden.
