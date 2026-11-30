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
- Classic-Inquiry und BLE-Scan wechseln sich ab. Neue BLE-Geräte müssen den
  HID-Service oder eine HID-Appearance bewerben. Gespeicherte Classic-Geräte
  werden direkt wiederverbunden; BLE-Geräte müssen zur Wiederverbindung
  werben. Gerichtete BLE-Werbung wird anhand gespeicherter Identitäten
  aufgelöst. Die Bridge akzeptiert auch eingehende Classic-HID-Verbindungen.
- Proprietäre 2,4-GHz-Dongles werden nicht unterstützt. Die frühere
  ESP32-S3-BLE-Firmware bleibt als separates PlatformIO-Environment vorhanden.

**Sicherheit:** Neue passende Bluetooth-Geräte in Reichweite können
automatisch eine Verbindung zur Bridge aufbauen und Eingaben am PC erzeugen.
Es gibt keine erlaubte Geräteliste. Pairing-Bestätigungen erfolgen über den
seriellen Monitor. BLE-Just-Works-Pairing wird ohne Bestätigung akzeptiert
und schützt nicht vor aktiven Angriffen. Für ältere Geräte erlaubt die Bridge
auch BLE Legacy Pairing; dessen Schutz ist schwächer als bei LE Secure
Connections. Das Board nur in einer kontrollierten Umgebung betreiben.

## Voraussetzungen

- Waveshare RP2350B-Plus-W mit Raspberry Pi Radio Module 2 und 16 MB Flash.
  Andere Pico-Boards haben andere Funk-Pins und benötigen eine angepasste
  Board-Konfiguration.
- USB-C-**Datenkabel** zum PC.
- PlatformIO Core oder PlatformIO für VS Code.

Der Standard-Build verwendet das Pico SDK und BTstack. Die Board-Konfiguration
verwendet für das Funkmodul GPIO36 (Enable), GPIO37 (Daten/IRQ), GPIO38
(Chip-Select) und GPIO39 (Clock).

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
3. Die Bluetooth-Classic- oder BLE-Tastatur oder -Maus in den Pairing-Modus versetzen.
   Die Bridge sucht automatisch und meldet Verbindung und HID-Deskriptor im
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

Classic-Link-Keys und BLE-Bonding-Daten werden im Flash gespeichert. Bei
einer Trennung sucht die Bridge erneut; Classic-Geräte können auch selbst
eine Wiederverbindung initiieren. Wenn Pairing oder Wiederverbindung scheitert,
Fehlermeldungen im Monitor beachten und die Kopplung gegebenenfalls auf der
Tastatur zurücksetzen.

## Tests

Die geräteunabhängige Logik für zusammengeführte Tastatur- und Maustasten
lässt sich mit einem C++11-Compiler testen:

```powershell
g++ -std=c++11 -I include test\test_bridge_state.cpp -o bridge-state-test.exe
.\bridge-state-test.exe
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
