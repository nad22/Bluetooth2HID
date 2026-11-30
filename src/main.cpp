#include <Arduino.h>
#include <NimBLEDevice.h>
#include <USB.h>
#include <USBHID.h>
#include <USBHIDKeyboard.h>
#include <USBHIDMouse.h>

#include "bridge_state.h"

namespace {

constexpr uint32_t kScanSeconds = 3;
constexpr uint32_t kRetryMs = 30000;
constexpr size_t kQueueLength = 128;
constexpr size_t kCooldownEntries = 8;

enum class EventType : uint8_t { Keyboard, Mouse, Disconnect };
struct Event {
    EventType type;
    uint8_t slot;
    uint8_t length;
    uint8_t data[bridge::kKeyboardBytes];
    uint32_t generation;
};

QueueHandle_t events;
portMUX_TYPE overflowLock = portMUX_INITIALIZER_UNLOCKED;
bool overflowed = false;
bool quarantined = false;
uint32_t generation = 0;
USBHIDKeyboard keyboardDescriptor;
USBHIDMouse mouseDescriptor;
USBHID usbHid;

void enqueue(Event event) {
    portENTER_CRITICAL(&overflowLock);
    const bool skip = quarantined;
    event.generation = generation;
    portEXIT_CRITICAL(&overflowLock);
    if (skip) return;
    if (xQueueSend(events, &event, 0) != pdTRUE) {
        portENTER_CRITICAL(&overflowLock);
        if (!quarantined) {
            ++generation;
            overflowed = true;
            quarantined = true;
        }
        portEXIT_CRITICAL(&overflowLock);
    }
}

class ClientCallbacks : public NimBLEClientCallbacks {
public:
    explicit ClientCallbacks(uint8_t slot) : slot_(slot) {}

    void onDisconnect(NimBLEClient* client) override {
        Serial.printf("Disconnected: %s\n", client->getPeerAddress().toString().c_str());
        Event event = {EventType::Disconnect, slot_, 0, {}, 0};
        enqueue(event);
    }

private:
    uint8_t slot_;
};

struct Slot {
    NimBLEClient* client = nullptr;
    ClientCallbacks* callbacks = nullptr;
};
Slot slots[bridge::kMaxDevices];

struct Cooldown {
    NimBLEAddress address;
    uint32_t until = 0;
    bool used = false;
};
Cooldown cooldowns[kCooldownEntries];
size_t nextCooldown = 0;

bool coolingDown(const NimBLEAddress& address) {
    const uint32_t now = millis();
    for (auto& entry : cooldowns) {
        if (entry.used && static_cast<int32_t>(now - entry.until) >= 0) entry.used = false;
        if (entry.used && entry.address == address) return true;
    }
    return false;
}

void defer(const NimBLEAddress& address) {
    Cooldown& entry = cooldowns[nextCooldown++ % kCooldownEntries];
    entry.address = address;
    entry.until = millis() + kRetryMs;
    entry.used = true;
}

void notification(uint8_t slot, EventType type, uint8_t* data, size_t length) {
    const size_t expected = type == EventType::Keyboard
        ? bridge::kKeyboardBytes : bridge::kMouseBytes;
    if (length != expected) {
        Serial.printf("Ignoring invalid boot report on slot %u: %u bytes (expected %u)\n",
                      slot, static_cast<unsigned>(length), static_cast<unsigned>(expected));
        return;
    }
    Event event = {type, slot, static_cast<uint8_t>(length), {}, 0};
    memcpy(event.data, data, length);
    enqueue(event);
}

bool subscribeBoot(NimBLERemoteService* service, const char* uuid,
                   uint8_t slot, EventType type, bool& found) {
    NimBLERemoteCharacteristic* characteristic = service->getCharacteristic(uuid);
    if (!characteristic) return true;
    found = true;
    if (!characteristic->canNotify()) {
        Serial.printf("Boot characteristic %s does not support notifications\n", uuid);
        return false;
    }
    return characteristic->subscribe(true,
        [slot, type](NimBLERemoteCharacteristic*, uint8_t* data, size_t length, bool) {
            notification(slot, type, data, length);
        }, true);
}

bool configureDevice(NimBLEClient* client, uint8_t slot) {
    if (!client->secureConnection()) {
        Serial.println("BLE pairing/encryption failed; passkey-only devices are not supported");
        return false;
    }
    NimBLERemoteService* hid = client->getService("1812");
    if (!hid) {
        Serial.println("No HID service");
        return false;
    }
    NimBLERemoteCharacteristic* protocol = hid->getCharacteristic("2a4e");
    if (!protocol || (!protocol->canWriteNoResponse() && !protocol->canWrite())) {
        Serial.println("HID boot protocol is not supported");
        return false;
    }
    const uint8_t bootMode = 0;
    if (!protocol->writeValue(&bootMode, 1, !protocol->canWriteNoResponse())) {
        Serial.println("Could not select HID boot protocol");
        return false;
    }
    bool found = false;
    if (!subscribeBoot(hid, "2a22", slot, EventType::Keyboard, found) ||
        !subscribeBoot(hid, "2a33", slot, EventType::Mouse, found)) {
        Serial.println("Could not subscribe to boot input reports");
        return false;
    }
    if (!found) Serial.println("No boot keyboard or mouse input characteristic");
    return found && client->isConnected();
}

void bleTask(void*) {
    NimBLEDevice::init("Bluetooth2HID");
    if (!NimBLEDevice::getInitialized()) {
        Serial.println("ERROR: BLE initialization failed");
        vTaskDelete(nullptr);
        return;
    }
    NimBLEDevice::setSecurityAuth(true, false, true);
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
    NimBLEScan* scan = NimBLEDevice::getScan();
    scan->setActiveScan(true);
    scan->setInterval(100);
    scan->setWindow(60);

    for (;;) {
        bool disconnect;
        bool resetPending;
        portENTER_CRITICAL(&overflowLock);
        disconnect = quarantined;
        resetPending = overflowed;
        portEXIT_CRITICAL(&overflowLock);
        if (disconnect) {
            bool connected = false;
            for (auto& slot : slots) {
                if (slot.client && slot.client->isConnected()) {
                    connected = true;
                    const int error = slot.client->disconnect();
                    if (error != 0 && error != BLE_HS_EALREADY && error != BLE_HS_ENOTCONN) {
                        Serial.printf("ERROR: BLE disconnect failed: %d\n", error);
                    }
                }
            }
            if (!connected && !resetPending) {
                portENTER_CRITICAL(&overflowLock);
                quarantined = false;
                portEXIT_CRITICAL(&overflowLock);
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        int freeSlot = -1;
        for (size_t i = 0; i < bridge::kMaxDevices; ++i) {
            if (!slots[i].client || !slots[i].client->isConnected()) {
                freeSlot = static_cast<int>(i);
                break;
            }
        }
        if (freeSlot < 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        NimBLEScanResults results = scan->start(kScanSeconds, false);
        bool attempted = false;
        for (int i = 0; i < results.getCount(); ++i) {
            NimBLEAdvertisedDevice device = results.getDevice(i);
            const uint16_t appearance = device.haveAppearance() ? device.getAppearance() : 0;
            if (!device.isConnectable() ||
                !(device.isAdvertisingService(NimBLEUUID("1812")) ||
                  appearance == 0x03c0 || appearance == 0x03c1 || appearance == 0x03c2)) {
                continue;
            }
            NimBLEAddress address = device.getAddress();
            bool connected = false;
            for (const auto& slot : slots) {
                if (slot.client && slot.client->isConnected() &&
                    slot.client->getPeerAddress() == address) connected = true;
            }
            if (connected || coolingDown(address)) continue;

            attempted = true;
            Serial.printf("Connecting to %s (%s)\n", address.toString().c_str(),
                          device.getName().c_str());
            Slot& slot = slots[freeSlot];
            if (!slot.client) {
                slot.client = NimBLEDevice::createClient();
                if (!slot.client) {
                    Serial.println("Could not create BLE client");
                    defer(address);
                    break;
                }
                slot.client->setClientCallbacks(slot.callbacks, false);
                slot.client->setConnectTimeout(10);
            }
            if (!slot.client->connect(&device) || !configureDevice(slot.client, freeSlot)) {
                Serial.printf("Device connection or setup failed (BLE error %d); retrying later\n",
                              slot.client->getLastError());
                defer(address);
                if (slot.client->isConnected()) {
                    const int error = slot.client->disconnect();
                    if (error != 0 && error != BLE_HS_EALREADY && error != BLE_HS_ENOTCONN) {
                        Serial.printf("ERROR: BLE disconnect failed: %d\n", error);
                    }
                }
            } else {
                Serial.printf("Boot HID ready in slot %d\n", freeSlot);
            }
            break;
        }
        scan->clearResults();
        if (!attempted) vTaskDelay(pdMS_TO_TICKS(100));
    }
}

bool sendKeyboard(const bridge::State& state) {
    const bridge::KeyboardReport report = state.keyboard();
    return usbHid.SendReport(HID_REPORT_ID_KEYBOARD, &report, sizeof(report), 100);
}

bool sendMouse(const bridge::MouseReport& report) {
    return usbHid.SendReport(HID_REPORT_ID_MOUSE, &report, sizeof(report), 100);
}

}  // namespace

void setup() {
    Serial.begin(115200);
    events = xQueueCreate(kQueueLength, sizeof(Event));
    if (!events) {
        Serial.println("ERROR: Could not allocate event queue");
        while (true) delay(1000);
    }
    for (size_t i = 0; i < bridge::kMaxDevices; ++i) {
        slots[i].callbacks = new ClientCallbacks(static_cast<uint8_t>(i));
    }
    keyboardDescriptor.begin();
    mouseDescriptor.begin();
    if (!USB.begin()) {
        Serial.println("ERROR: USB initialization failed");
        while (true) delay(1000);
    }
    if (xTaskCreate(bleTask, "ble-manager", 8192, nullptr, 1, nullptr) != pdPASS) {
        Serial.println("ERROR: Could not start BLE manager");
        while (true) delay(1000);
    }
    Serial.println("Bluetooth2HID started; scanning for BLE boot HID devices");
}

void loop() {
    static bridge::State state;
    static bool wasReady = false;
    static bool keyboardDirty = true;
    static bool mouseDirty = true;

    portENTER_CRITICAL(&overflowLock);
    const bool lostEvents = overflowed;
    portEXIT_CRITICAL(&overflowLock);
    if (lostEvents) {
        Serial.println("ERROR: HID event queue overflow; releasing input and disconnecting devices");
        xQueueReset(events);
        state.clearAll();
        keyboardDirty = mouseDirty = true;
        portENTER_CRITICAL(&overflowLock);
        overflowed = false;
        portEXIT_CRITICAL(&overflowLock);
    }

    const bool ready = usbHid.ready();
    if (ready && !wasReady) keyboardDirty = mouseDirty = true;
    wasReady = ready;
    if (ready && keyboardDirty) {
        if (!sendKeyboard(state)) {
            Serial.println("ERROR: USB keyboard report failed; retrying");
            delay(10);
            return;
        }
        keyboardDirty = false;
    }
    if (ready && mouseDirty) {
        const bridge::MouseReport report = {state.buttons(), 0, 0, 0, 0};
        if (!sendMouse(report)) {
            Serial.println("ERROR: USB mouse report failed; retrying");
            delay(10);
            return;
        }
        mouseDirty = false;
    }

    Event event;
    if (xQueueReceive(events, &event, pdMS_TO_TICKS(5)) != pdTRUE) return;
    portENTER_CRITICAL(&overflowLock);
    const bool currentEvent = !quarantined && event.generation == generation;
    portEXIT_CRITICAL(&overflowLock);
    if (!currentEvent) return;
    if (event.type == EventType::Keyboard) {
        state.keyboard(event.slot, event.data, event.length);
        keyboardDirty = true;
    } else if (event.type == EventType::Mouse) {
        bridge::MouseReport report;
        if (state.mouse(event.slot, event.data, event.length, report)) {
            if (ready && !sendMouse(report)) {
                Serial.println("ERROR: USB mouse report failed; movement lost");
                mouseDirty = true;
            }
        }
    } else {
        state.clear(event.slot);
        keyboardDirty = mouseDirty = true;
    }
}
