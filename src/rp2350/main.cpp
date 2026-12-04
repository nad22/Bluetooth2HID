#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "pico/cyw43_arch.h"
#include "btstack.h"
#include "bridge_ble.h"
#include "bridge_state.h"
#include "bridge_controls.h"
#include "bridge_display.h"
#include "bridge_usb.h"
#include "ble/le_device_db.h"

namespace {

constexpr size_t kDevices = bridge::kMaxDevices;
constexpr size_t kQueueSize = 128;
constexpr uint32_t kRetryMs = 30000;
constexpr uint32_t kConnectTimeoutMs = 30000;
constexpr uint32_t kBleScanMs = 5000;
constexpr size_t kKnownDevices = 16;
constexpr uint32_t kAdvertisementLogIntervalMs = 5000;

enum class Transport : uint8_t { Classic, Ble };

struct Device {
    bool used = false;
    bool pending = false;
    bool descriptor = false;
    bool hidStarted = false;
    bool securityPairing = false;
    uint8_t buttons = 0;
    uint32_t reports = 0;
    uint32_t keyboardReports = 0;
    uint32_t nonemptyKeyboardReports = 0;
    uint32_t keypressReports = 0;
    uint32_t rolloverReports = 0;
    uint16_t cid = 0;
    hci_con_handle_t handle = HCI_CON_HANDLE_INVALID;
    Transport transport = Transport::Classic;
    bd_addr_t address = {};
    uint32_t started = 0;
};

struct KnownDevice {
    bool used = false;
    bd_addr_t address = {};
    uint32_t retryAt = 0;
};

enum class Kind : uint8_t { Keyboard, Mouse };
struct UsbEvent {
    Kind kind;
    bridge::KeyboardReport keyboard;
    bridge::MouseReport mouse;
};

Device devices[kDevices];
KnownDevice known[kKnownDevices];
KnownDevice knownBle[kKnownDevices];
KnownDevice advertisementLog[kKnownDevices];
size_t nextAdvertisementLog = 0;
bridge::State state;
UsbEvent queue[kQueueSize];
size_t queueHead = 0;
size_t queueCount = 0;
uint32_t usbKeyboardReports = 0;
bool overflow = false;
bool quarantine = false;
bool wasMounted = false;
bool stackReady = false;
bool scanning = false;
bool bleScanning = false;
bool bleScanNext = true;
uint32_t bleScanEnd = 0;
uint32_t nextIdentityLookup = 0;
bool identityLookupPending = false;
uint32_t identityGeneration = 0;
uint32_t lookupGeneration = 0;
bd_addr_t lookupAddress = {};
bd_addr_type_t lookupType = BD_ADDR_TYPE_UNKNOWN;
bool connecting = false;
bool candidateValid = false;
bd_addr_t candidate;
uint32_t nextScan = 0;
uint8_t descriptors[4096];
uint8_t bleDescriptors[4096];
bool pairingEnabled = false;
bool approvalActive = false;
Transport approvalTransport = Transport::Classic;
bd_addr_t approvalAddress = {};
bd_addr_type_t approvalType = BD_ADDR_TYPE_UNKNOWN;
uint32_t approvalUntil = 0;
bool approvedValid = false;
bd_addr_t approvedAddress = {};
bool lookupHid = false;
uint32_t pairingUntil = 0;
bool deletingBonds = false;
uint32_t deleteStarted = 0;
bridge::Menu menu;
const char* message = "";
bridge::Button button;
btstack_packet_callback_registration_t hciRegistration;
btstack_packet_callback_registration_t smRegistration;

enum class Pairing : uint8_t { None, Pin, Passkey, Confirm, Display };
Pairing pairing = Pairing::None;
Transport pairingTransport = Transport::Classic;
hci_con_handle_t pairingHandle = HCI_CON_HANDLE_INVALID;
bd_addr_t pairingAddress;
uint32_t pairingNumber = 0;
uint32_t nextPrompt = 0;
char command[32];
size_t commandLength = 0;

void logf(const char* format, ...) {
    char buffer[192];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    usb::log(buffer);
}

bool elapsed(uint32_t now, uint32_t until) {
    return static_cast<int32_t>(now - until) >= 0;
}

bool classicBonded(const bd_addr_t address) {
    link_key_t key;
    link_key_type_t type;
    bd_addr_t copy;
    memcpy(copy, address, sizeof(copy));
    const bool found = gap_get_link_key_for_bd_addr(copy, key, &type);
    memset(key, 0, sizeof(key));
    return found;
}

int classicBondCount() {
    btstack_link_key_iterator_t iterator;
    if (!gap_link_key_iterator_init(&iterator)) return -1;
    bd_addr_t address;
    link_key_t key;
    link_key_type_t type;
    int count = 0;
    while (gap_link_key_iterator_get_next(&iterator, address, key, &type)) ++count;
    memset(key, 0, sizeof(key));
    gap_link_key_iterator_done(&iterator);
    return count;
}

bool bleBondedAddress(bd_addr_type_t addressType, const bd_addr_t address) {
    for (int i = 0; i < le_device_db_max_count(); ++i) {
        int storedType = BD_ADDR_TYPE_UNKNOWN;
        bd_addr_t storedAddress;
        sm_key_t irk;
        le_device_db_info(i, &storedType, storedAddress, irk);
        const bool sameAddressType = storedType == static_cast<int>(addressType);
        const bool sameIdentityType =
            (addressType == BD_ADDR_TYPE_LE_RANDOM &&
             storedType == BD_ADDR_TYPE_LE_RANDOM_IDENTITY) ||
            (addressType == BD_ADDR_TYPE_LE_RANDOM_IDENTITY &&
             storedType == BD_ADDR_TYPE_LE_RANDOM) ||
            (addressType == BD_ADDR_TYPE_LE_PUBLIC &&
             storedType == BD_ADDR_TYPE_LE_PUBLIC_IDENTITY) ||
            (addressType == BD_ADDR_TYPE_LE_PUBLIC_IDENTITY &&
             storedType == BD_ADDR_TYPE_LE_PUBLIC);
        const bool matches = (sameAddressType || sameIdentityType) &&
                             memcmp(storedAddress, address, sizeof(storedAddress)) == 0;
        memset(irk, 0, sizeof(irk));
        if (matches) return true;
    }
    return false;
}

bool classicAllowed(const bd_addr_t address) {
    return classicBonded(address) ||
           (pairingEnabled && approvedValid && memcmp(address, approvedAddress, 6) == 0);
}

bool classicPairingAllowed(const bd_addr_t address) {
    return pairingEnabled && !deletingBonds && approvedValid &&
           memcmp(address, approvedAddress, 6) == 0;
}

void setPairing(bool enabled, uint32_t now) {
    if (deletingBonds || !stackReady) {
        logf("ERROR: Bluetooth unavailable for pairing\r\n");
        return;
    }
    pairingEnabled = enabled;
    approvalActive = false;
    approvedValid = false;
    ++identityGeneration;
    pairingUntil = now + 120000;
    gap_set_bondable_mode(enabled ? 1 : 0);
    gap_discoverable_control(enabled ? 1 : 0);
    if (!enabled) {
        hci_con_handle_t handles[kDevices + 1];
        size_t count = 0;
        for (const auto& device : devices) {
            if (device.used && device.transport == Transport::Ble && device.securityPairing &&
                device.handle != HCI_CON_HANDLE_INVALID) handles[count++] = device.handle;
        }
        if (pairing != Pairing::None && pairingTransport == Transport::Classic) {
            const auto* connection = hci_connection_for_bd_addr_and_type(pairingAddress, BD_ADDR_TYPE_ACL);
            if (connection && connection->con_handle != HCI_CON_HANDLE_INVALID)
                handles[count++] = connection->con_handle;
        }
        pairing = Pairing::None;
        for (size_t i = 0; i < count; ++i) {
            const uint8_t result = gap_disconnect(handles[i]);
            if (result && result != ERROR_CODE_COMMAND_DISALLOWED)
                logf("ERROR: pairing cancellation failed: 0x%02x\r\n", result);
        }
    }
    candidateValid = false;
    nextScan = now;
    logf("Pairing mode: %s\r\n", enabled ? "on (120 seconds)" : "off");
}

void append(const UsbEvent& event) {
    if (!usb::mounted()) return;
    if (queueCount == kQueueSize) {
        overflow = true;
        quarantine = true;
        return;
    }
    queue[(queueHead + queueCount) % kQueueSize] = event;
    ++queueCount;
}

void queueKeyboard() {
    UsbEvent event = {};
    event.kind = Kind::Keyboard;
    event.keyboard = state.keyboard();
    append(event);
}

void queueMouse(const bridge::MouseReport& mouse) {
    UsbEvent event = {};
    event.kind = Kind::Mouse;
    event.mouse = mouse;
    append(event);
}

void releaseSlot(size_t slot) {
    state.clear(slot);
    queueKeyboard();
    queueMouse({state.buttons(), 0, 0, 0, 0});
}

int deviceForCid(uint16_t cid, Transport transport = Transport::Classic) {
    for (size_t i = 0; i < kDevices; ++i) {
        if (devices[i].used && devices[i].transport == transport &&
            devices[i].cid == cid) return static_cast<int>(i);
    }
    return -1;
}

int deviceForHandle(hci_con_handle_t handle) {
    for (size_t i = 0; i < kDevices; ++i) {
        if (devices[i].used && devices[i].transport == Transport::Ble &&
            devices[i].handle == handle) return static_cast<int>(i);
    }
    return -1;
}

int deviceForAddress(const bd_addr_t address) {
    for (size_t i = 0; i < kDevices; ++i) {
        if (devices[i].used && memcmp(devices[i].address, address, 6) == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int freeDevice() {
    for (size_t i = 0; i < kDevices; ++i) {
        if (!devices[i].used) return static_cast<int>(i);
    }
    return -1;
}

KnownDevice* remember(const bd_addr_t address) {
    for (auto& item : known) {
        if (item.used && memcmp(item.address, address, 6) == 0) return &item;
    }
    for (auto& item : known) {
        if (!item.used) {
            item.used = true;
            memcpy(item.address, address, 6);
            return &item;
        }
    }
    logf("ERROR: Bluetooth device list is full\r\n");
    return nullptr;
}

void defer(const bd_addr_t address, uint32_t delay = kRetryMs) {
    KnownDevice* item = remember(address);
    if (item) item->retryAt = to_ms_since_boot(get_absolute_time()) + delay;
}

bool bleRetryReady(const bd_addr_t address, uint32_t now) {
    for (const auto& item : knownBle) {
        if (item.used && memcmp(item.address, address, 6) == 0) {
            return elapsed(now, item.retryAt);
        }
    }
    return true;
}

void deferBle(const bd_addr_t address, uint32_t delay = kRetryMs) {
    KnownDevice* target = nullptr;
    for (auto& item : knownBle) {
        if (item.used && memcmp(item.address, address, 6) == 0) {
            target = &item;
            break;
        }
        if (!target && !item.used) target = &item;
    }
    if (!target) {
        logf("ERROR: BLE retry list is full\r\n");
        return;
    }
    target->used = true;
    memcpy(target->address, address, 6);
    target->retryAt = to_ms_since_boot(get_absolute_time()) + delay;
}

void beginConnect(const bd_addr_t address) {
    if (deletingBonds || !classicAllowed(address)) return;
    int index = freeDevice();
    if (index < 0 || connecting || deviceForAddress(address) >= 0) return;
    Device& device = devices[index];
    device = {};
    device.used = true;
    device.pending = true;
    memcpy(device.address, address, 6);
    device.started = to_ms_since_boot(get_absolute_time());
    connecting = true;
    logf("Connecting to %s\r\n", bd_addr_to_str(address));
    const uint8_t status = hid_host_connect(device.address, HID_PROTOCOL_MODE_REPORT,
                                            &device.cid);
    if (status != ERROR_CODE_SUCCESS) {
        logf("ERROR: HID connect failed: 0x%02x\r\n", status);
        defer(address);
        device = {};
        connecting = false;
    }
}

int8_t clampAxis(int32_t value) {
    return static_cast<int8_t>(std::max<int32_t>(-127, std::min<int32_t>(127, value)));
}

void inputReport(size_t slot, const uint8_t* descriptor, uint16_t descriptorSize,
                 const uint8_t* report, uint16_t length) {
    if (quarantine || deletingBonds) return;
    if (!length || !descriptor || !descriptorSize) {
        logf("ERROR: invalid HID input report\r\n");
        return;
    }
    btstack_hid_parser_t parser;
    btstack_hid_parser_init(&parser, descriptor, descriptorSize, HID_REPORT_TYPE_INPUT,
                            report, length);
    uint8_t keyReport[8] = {};
    size_t count = 0;
    bool hasKeyboard = false;
    bool hasButtons = false;
    bool hasMouse = false;
    uint8_t buttons = 0;
    int32_t x = 0, y = 0, wheel = 0;
    while (btstack_hid_parser_has_more(&parser)) {
        uint16_t page, usage;
        int32_t value;
        btstack_hid_parser_get_field(&parser, &page, &usage, &value);
        if (page == 0x07) {
            hasKeyboard = true;
            if (!value) continue;
            if (usage >= 0xe0 && usage <= 0xe7) {
                keyReport[0] |= 1u << (usage - 0xe0);
            } else if (usage >= 4 && usage <= 0xdf) {
                if (count < 6) keyReport[2 + count] = static_cast<uint8_t>(usage);
                ++count;
            } else if (usage >= 1 && usage <= 3) {
                count = 7;
            }
        } else if (page == 0x09) {
            hasButtons = true;
            if (value && usage >= 1 && usage <= 3) buttons |= 1u << (usage - 1);
        } else if (page == 0x01) {
            if (usage == 0x30) { x = value; hasMouse = true; }
            if (usage == 0x31) { y = value; hasMouse = true; }
            if (usage == 0x38) { wheel = value; hasMouse = true; }
        }
    }
    if (hasKeyboard) {
        ++devices[slot].keyboardReports;
        if (count || keyReport[0]) ++devices[slot].nonemptyKeyboardReports;
        if (count > 6) ++devices[slot].rolloverReports;
        else if (count) ++devices[slot].keypressReports;
        if (count > 6) memset(keyReport + 2, 1, 6);
        state.keyboard(slot, keyReport, sizeof(keyReport));
        queueKeyboard();
    }
    if (hasButtons || hasMouse) {
        if (hasButtons) devices[slot].buttons = buttons;
        const uint8_t mouseData[3] = {devices[slot].buttons, static_cast<uint8_t>(clampAxis(x)),
                                      static_cast<uint8_t>(clampAxis(y))};
        bridge::MouseReport mouse;
        state.mouse(slot, mouseData, sizeof(mouseData), mouse);
        mouse.wheel = clampAxis(wheel);
        queueMouse(mouse);
    }
}

void hidEvent(uint8_t packetType, uint16_t, uint8_t* packet, uint16_t) {
    if (packetType != HCI_EVENT_PACKET ||
        hci_event_packet_get_type(packet) != HCI_EVENT_HID_META) return;
    switch (hci_event_hid_meta_get_subevent_code(packet)) {
    case HID_SUBEVENT_INCOMING_CONNECTION: {
        const uint16_t cid = hid_subevent_incoming_connection_get_hid_cid(packet);
        bd_addr_t address;
        hid_subevent_incoming_connection_get_address(packet, address);
        int slot = freeDevice();
        if (hid_subevent_incoming_connection_get_status(packet) != ERROR_CODE_SUCCESS ||
            slot < 0 || connecting || quarantine || deletingBonds ||
            !classicAllowed(address)) {
            hid_host_decline_connection(cid);
            break;
        }
        if (bleScanning) {
            gap_stop_scan();
            bleScanning = false;
            bleScanNext = false;
        }
        Device& device = devices[slot];
        device = {};
        device.used = true;
        device.pending = true;
        device.cid = cid;
        hid_subevent_incoming_connection_get_address(packet, device.address);
        device.started = to_ms_since_boot(get_absolute_time());
        connecting = true;
        const uint8_t status = hid_host_accept_connection(cid, HID_PROTOCOL_MODE_REPORT);
        if (status != ERROR_CODE_SUCCESS) {
            logf("ERROR: incoming HID connection: 0x%02x\r\n", status);
            device = {};
            connecting = false;
        }
        break;
    }
    case HID_SUBEVENT_CONNECTION_OPENED: {
        const uint16_t cid = hid_subevent_connection_opened_get_hid_cid(packet);
        int slot = deviceForCid(cid);
        if (slot < 0) break;
        Device& device = devices[slot];
        const uint8_t status = hid_subevent_connection_opened_get_status(packet);
        if (status != ERROR_CODE_SUCCESS) {
            connecting = false;
            logf("ERROR: HID connection failed: 0x%02x\r\n", status);
            defer(device.address);
            releaseSlot(slot);
            device = {};
            break;
        }
        hid_subevent_connection_opened_get_bd_addr(packet, device.address);
        remember(device.address);
        logf("Connected: %s\r\n", bd_addr_to_str(device.address));
        break;
    }
    case HID_SUBEVENT_DESCRIPTOR_AVAILABLE: {
        const uint16_t cid = hid_subevent_descriptor_available_get_hid_cid(packet);
        int slot = deviceForCid(cid);
        if (slot < 0) break;
        const uint8_t status = hid_subevent_descriptor_available_get_status(packet);
        devices[slot].pending = false;
        connecting = false;
        if (status == ERROR_CODE_SUCCESS) {
            devices[slot].descriptor = true;
            logf("HID descriptor ready\r\n");
        } else {
            logf("ERROR: HID descriptor unavailable: 0x%02x\r\n", status);
            defer(devices[slot].address);
            hid_host_disconnect(cid);
        }
        break;
    }
    case HID_SUBEVENT_REPORT: {
        const uint16_t cid = hid_subevent_report_get_hid_cid(packet);
        int slot = deviceForCid(cid);
        if (slot >= 0 && devices[slot].descriptor) {
            const uint8_t* report = hid_subevent_report_get_report(packet);
            const uint16_t length = hid_subevent_report_get_report_len(packet);
            if (length >= 2 && report[0] == 0xa1) {
                inputReport(slot, hid_descriptor_storage_get_descriptor_data(cid),
                            hid_descriptor_storage_get_descriptor_len(cid), report + 1, length - 1);
            } else {
                logf("ERROR: invalid Classic HID report\r\n");
            }
        }
        break;
    }
    case HID_SUBEVENT_CONNECTION_CLOSED: {
        int slot = deviceForCid(hid_subevent_connection_closed_get_hid_cid(packet));
        if (slot >= 0) {
            if (devices[slot].pending) connecting = false;
            logf("Disconnected: %s\r\n", bd_addr_to_str(devices[slot].address));
            defer(devices[slot].address);
            releaseSlot(slot);
            devices[slot] = {};
        }
        break;
    }
    default:
        break;
    }
}

void beginBleConnect(const bd_addr_t address, bd_addr_type_t addressType) {
    const int slot = freeDevice();
    if (slot < 0 || connecting || deletingBonds || deviceForAddress(address) >= 0) return;
    Device& device = devices[slot];
    device = {};
    device.used = true;
    device.pending = true;
    device.transport = Transport::Ble;
    device.started = to_ms_since_boot(get_absolute_time());
    memcpy(device.address, address, 6);
    connecting = true;
    logf("Connecting to BLE %s\r\n", bd_addr_to_str(address));
    const uint8_t status = gap_connect(address, addressType);
    if (status != ERROR_CODE_SUCCESS) {
        logf("ERROR: BLE connect failed: 0x%02x\r\n", status);
        deferBle(address);
        device = {};
        connecting = false;
        nextScan = to_ms_since_boot(get_absolute_time()) + 3000;
    }
}

void requestApproval(Transport transport, const bd_addr_t address, bd_addr_type_t type,
                     uint32_t now) {
    if (approvalActive || !pairingEnabled || deletingBonds || connecting) return;
    approvalActive = true;
    approvalTransport = transport;
    approvalType = type;
    memcpy(approvalAddress, address, sizeof(approvalAddress));
    approvalUntil = now + 30000;
    if (bleScanning) {
        gap_stop_scan();
        bleScanning = false;
        bleScanNext = false;
    }
    logf("New %s device %s found. Short press or 'yes' pairs, 3 s or 'no' rejects\r\n",
         transport == Transport::Ble ? "BLE" : "Classic", bd_addr_to_str(address));
}

void answerApproval(bool accept, uint32_t now) {
    if (!approvalActive) return;
    approvalActive = false;
    nextScan = now + 500;
    if (!accept || !pairingEnabled || deletingBonds) {
        if (approvalTransport == Transport::Ble) deferBle(approvalAddress, 60000);
        else defer(approvalAddress, 60000);
        logf("Pairing candidate rejected\r\n");
        return;
    }
    approvedValid = true;
    memcpy(approvedAddress, approvalAddress, sizeof(approvedAddress));
    if (approvalTransport == Transport::Ble) beginBleConnect(approvalAddress, approvalType);
    else beginConnect(approvalAddress);
}

void bleHidEvent(uint8_t, uint16_t, uint8_t* packet, uint16_t) {
    if (hci_event_packet_get_type(packet) != HCI_EVENT_GATTSERVICE_META) return;
    switch (hci_event_gattservice_meta_get_subevent_code(packet)) {
    case GATTSERVICE_SUBEVENT_HID_SERVICE_CONNECTED: {
        const uint16_t cid = gattservice_subevent_hid_service_connected_get_hids_cid(packet);
        const int slot = deviceForCid(cid, Transport::Ble);
        if (slot < 0) break;
        const uint8_t status = gattservice_subevent_hid_service_connected_get_status(packet);
        if (status != ERROR_CODE_SUCCESS) {
            logf("ERROR: BLE HID discovery failed: 0x%02x\r\n", status);
            gap_disconnect(devices[slot].handle);
        } else {
            devices[slot].descriptor = true;
            devices[slot].pending = false;
            connecting = false;
            logf("BLE HID ready: %s\r\n", bd_addr_to_str(devices[slot].address));
        }
        break;
    }
    case GATTSERVICE_SUBEVENT_HID_REPORT: {
        const uint16_t cid = gattservice_subevent_hid_report_get_hids_cid(packet);
        const int slot = deviceForCid(cid, Transport::Ble);
        if (slot < 0 || !devices[slot].descriptor) break;
        ++devices[slot].reports;
        const uint8_t service = gattservice_subevent_hid_report_get_service_index(packet);
        const uint8_t* descriptor = hids_host_descriptor_storage_get_descriptor_data(cid, service);
        const uint16_t descriptorSize = hids_host_descriptor_storage_get_descriptor_len(cid, service);
        const uint8_t* report = gattservice_subevent_hid_report_get_report(packet);
        uint16_t length = gattservice_subevent_hid_report_get_report_len(packet);
        if (!descriptor || !descriptorSize ||
            !bridge::normalizeBleReport(btstack_hid_report_id_declared(descriptor, descriptorSize),
                                        report, length)) {
            logf("ERROR: invalid BLE HID report or descriptor\r\n");
            break;
        }
        inputReport(slot, descriptor, descriptorSize, report, length);
        break;
    }
    case GATTSERVICE_SUBEVENT_HID_SERVICE_DISCONNECTED: {
        const int slot = deviceForCid(
            gattservice_subevent_hid_service_disconnected_get_hids_cid(packet), Transport::Ble);
        if (slot >= 0) {
            if (devices[slot].pending) {
                connecting = false;
                deferBle(devices[slot].address);
            }
            if (pairingTransport == Transport::Ble &&
                pairingHandle == devices[slot].handle) pairing = Pairing::None;
            logf("BLE HID disconnected: %s\r\n", bd_addr_to_str(devices[slot].address));
            releaseSlot(slot);
            devices[slot] = {};
            nextScan = to_ms_since_boot(get_absolute_time()) + 1000;
        }
        break;
    }
    default:
        break;
    }
}

void bleStartHid(hci_con_handle_t handle, uint8_t status) {
    const int slot = deviceForHandle(handle);
    if (slot < 0 || !devices[slot].pending) return;
    if (deletingBonds) {
        gap_disconnect(handle);
        return;
    }
    if (status != ERROR_CODE_SUCCESS) {
        logf("ERROR: BLE security failed: 0x%02x\r\n", status);
        gap_disconnect(handle);
        return;
    }
    if (devices[slot].hidStarted) return;
    devices[slot].hidStarted = true;
    const uint8_t result = hids_host_connect(handle, bleHidEvent, HID_PROTOCOL_MODE_REPORT,
                                             &devices[slot].cid);
    if (result != ERROR_CODE_SUCCESS) {
        logf("ERROR: BLE HID setup failed: 0x%02x\r\n", result);
        gap_disconnect(handle);
    }
}

void securityEvent(uint8_t packetType, uint16_t, uint8_t* packet, uint16_t) {
    if (packetType != HCI_EVENT_PACKET) return;
    switch (hci_event_packet_get_type(packet)) {
    case SM_EVENT_PAIRING_STARTED:
        {
        const auto handle = sm_event_pairing_started_get_handle(packet);
        const int slot = deviceForHandle(handle);
        if (slot >= 0) devices[slot].securityPairing = true;
        if (!pairingEnabled || deletingBonds) {
            logf("ERROR: BLE pairing blocked\r\n");
            sm_bonding_decline(handle);
            gap_disconnect(handle);
        }
        break;
        }
    case SM_EVENT_JUST_WORKS_REQUEST:
        if (pairingEnabled && !deletingBonds) {
            sm_just_works_confirm(sm_event_just_works_request_get_handle(packet));
            logf("BLE Just Works pairing accepted\r\n");
        } else {
            sm_bonding_decline(sm_event_just_works_request_get_handle(packet));
        }
        break;
    case SM_EVENT_NUMERIC_COMPARISON_REQUEST:
        if (!pairingEnabled || deletingBonds) {
            sm_bonding_decline(sm_event_numeric_comparison_request_get_handle(packet));
            break;
        }
        pairing = Pairing::Confirm;
        pairingTransport = Transport::Ble;
        pairingHandle = sm_event_numeric_comparison_request_get_handle(packet);
        pairingNumber = sm_event_numeric_comparison_request_get_passkey(packet);
        nextPrompt = 0;
        break;
    case SM_EVENT_PASSKEY_DISPLAY_NUMBER:
        if (!pairingEnabled || deletingBonds) {
            sm_bonding_decline(sm_event_passkey_display_number_get_handle(packet));
            break;
        }
        pairing = Pairing::Display;
        pairingTransport = Transport::Ble;
        pairingHandle = sm_event_passkey_display_number_get_handle(packet);
        pairingNumber = sm_event_passkey_display_number_get_passkey(packet);
        nextPrompt = 0;
        break;
    case SM_EVENT_PASSKEY_INPUT_NUMBER:
        if (!pairingEnabled || deletingBonds) {
            sm_bonding_decline(sm_event_passkey_input_number_get_handle(packet));
            break;
        }
        pairing = Pairing::Passkey;
        pairingTransport = Transport::Ble;
        pairingHandle = sm_event_passkey_input_number_get_handle(packet);
        nextPrompt = 0;
        break;
    case SM_EVENT_PAIRING_COMPLETE:
        {
        const int slot = deviceForHandle(sm_event_pairing_complete_get_handle(packet));
        if (slot >= 0) devices[slot].securityPairing = false;
        pairing = Pairing::None;
        const uint8_t status = sm_event_pairing_complete_get_status(packet);
        if (status != ERROR_CODE_SUCCESS) {
            logf("ERROR: BLE pairing reason: 0x%02x\r\n",
                 sm_event_pairing_complete_get_reason(packet));
        } else {
            logf("BLE pairing complete; stored bonds: %d\r\n", le_device_db_count());
            if (pairingEnabled) {
                setPairing(false, to_ms_since_boot(get_absolute_time()));
                menu.showStatus();
            }
        }
        bleStartHid(sm_event_pairing_complete_get_handle(packet),
                    status);
        break;
        }
    case SM_EVENT_REENCRYPTION_COMPLETE:
        logf("BLE bond re-encryption: %s (0x%02x)\r\n",
             sm_event_reencryption_complete_get_status(packet) == ERROR_CODE_SUCCESS
                 ? "success" : "failed",
             sm_event_reencryption_complete_get_status(packet));
        bleStartHid(sm_event_reencryption_complete_get_handle(packet),
                    sm_event_reencryption_complete_get_status(packet));
        break;
    case SM_EVENT_IDENTITY_RESOLVING_SUCCEEDED:
        if (sm_event_identity_resolving_succeeded_get_handle(packet) == HCI_CON_HANDLE_INVALID &&
            identityLookupPending) {
            bd_addr_t address;
            sm_event_identity_resolving_succeeded_get_address(packet, address);
            const auto type = static_cast<bd_addr_type_t>(
                sm_event_identity_resolving_succeeded_get_addr_type(packet));
            const bool valid = lookupGeneration == identityGeneration &&
                type == lookupType && memcmp(address, lookupAddress, 6) == 0;
            bd_addr_t identityAddress;
            sm_event_identity_resolving_succeeded_get_identity_address(packet, identityAddress);
            identityLookupPending = false;
            if (!valid || !bleScanning || connecting || quarantine || deletingBonds ||
                approvalActive) break;
            logf("BLE identity resolved: %s -> %s\r\n", bd_addr_to_str(address),
                 bd_addr_to_str(identityAddress));
            if (deviceForAddress(identityAddress) >= 0 ||
                !bleRetryReady(identityAddress, to_ms_since_boot(get_absolute_time()))) break;
            gap_stop_scan();
            bleScanning = false;
            bleScanNext = false;
            beginBleConnect(address, type);
        }
        break;
    case SM_EVENT_IDENTITY_RESOLVING_FAILED:
        if (sm_event_identity_resolving_failed_get_handle(packet) == HCI_CON_HANDLE_INVALID &&
            identityLookupPending) {
            identityLookupPending = false;
            logf("BLE identity unresolved: %s hid=%u\r\n", bd_addr_to_str(lookupAddress),
                 lookupHid ? 1u : 0u);
            if (lookupGeneration == identityGeneration && bleScanning &&
                bleBondedAddress(lookupType, lookupAddress) && !connecting &&
                !quarantine && !deletingBonds && !approvalActive) {
                logf("BLE stored identity matched directly: %s\r\n",
                     bd_addr_to_str(lookupAddress));
                gap_stop_scan();
                bleScanning = false;
                bleScanNext = false;
                beginBleConnect(lookupAddress, lookupType);
            } else if (lookupHid && lookupGeneration == identityGeneration && bleScanning &&
                !connecting && !quarantine && !deletingBonds && !approvalActive &&
                deviceForAddress(lookupAddress) < 0) {
                requestApproval(Transport::Ble, lookupAddress, lookupType,
                                to_ms_since_boot(get_absolute_time()));
            }
        }
        break;
    default:
        break;
    }
}

bool isBleHidAdvertisement(const uint8_t* data, uint8_t length) {
    if (ad_data_contains_uuid16(length, data, 0x1812)) return true;
    ad_context_t iterator;
    for (ad_iterator_init(&iterator, length, data); ad_iterator_has_more(&iterator);
         ad_iterator_next(&iterator)) {
        if (ad_iterator_get_data_type(&iterator) == BLUETOOTH_DATA_TYPE_APPEARANCE &&
            ad_iterator_get_data_len(&iterator) >= 2) {
            const uint8_t* appearance = ad_iterator_get_data(&iterator);
            const uint16_t value = appearance[0] | (appearance[1] << 8);
            if (value == 0x03c0 || value == 0x03c1 || value == 0x03c2) return true;
        }
    }
    return false;
}

void logAdvertisement(const bd_addr_t address, bd_addr_type_t addressType,
                      uint8_t eventType, int8_t rssi, bool hid, uint8_t length,
                      const uint8_t* data, uint32_t now) {
    KnownDevice* entry = nullptr;
    for (auto& item : advertisementLog) {
        if (item.used && memcmp(item.address, address, 6) == 0) {
            entry = &item;
            break;
        }
    }
    if (entry && !elapsed(now, entry->retryAt)) return;
    if (!entry) {
        for (auto& item : advertisementLog) {
            if (!item.used) {
                entry = &item;
                break;
            }
        }
    }
    if (!entry) {
        entry = &advertisementLog[nextAdvertisementLog];
        nextAdvertisementLog = (nextAdvertisementLog + 1) % kKnownDevices;
    }
    entry->used = true;
    memcpy(entry->address, address, sizeof(entry->address));
    entry->retryAt = now + kAdvertisementLogIntervalMs;
    char name[18] = {};
    ad_context_t iterator;
    for (ad_iterator_init(&iterator, length, data); ad_iterator_has_more(&iterator);
         ad_iterator_next(&iterator)) {
        const uint8_t dataType = ad_iterator_get_data_type(&iterator);
        if (dataType != BLUETOOTH_DATA_TYPE_SHORTENED_LOCAL_NAME &&
            dataType != BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME) continue;
        const uint8_t* value = ad_iterator_get_data(&iterator);
        const uint8_t nameLength = ad_iterator_get_data_len(&iterator);
        size_t used = 0;
        while (used < nameLength && used + 1 < sizeof(name) &&
               value[used] >= 32 && value[used] <= 126) {
            name[used] = static_cast<char>(value[used]);
            ++used;
        }
        name[used] = 0;
        break;
    }
    logf("BLE ADV %s type=%u event=%u rssi=%d hid=%u len=%u name='%s'\r\n",
         bd_addr_to_str(address), static_cast<unsigned>(addressType),
         static_cast<unsigned>(eventType), static_cast<int>(rssi), hid ? 1u : 0u,
         static_cast<unsigned>(length), name[0] ? name : "-");
}

void loadBonds() {
    btstack_link_key_iterator_t iterator;
    if (!gap_link_key_iterator_init(&iterator)) {
        logf("ERROR: Could not read Bluetooth bonds\r\n");
        return;
    }
    bd_addr_t address;
    link_key_t key;
    link_key_type_t type;
    while (gap_link_key_iterator_get_next(&iterator, address, key, &type)) {
        remember(address);
    }
    memset(key, 0, sizeof(key));
    gap_link_key_iterator_done(&iterator);
    logf("Stored bonds: Classic %d, BLE %d\r\n", classicBondCount(),
         le_device_db_count());
}

void hciEvent(uint8_t packetType, uint16_t, uint8_t* packet, uint16_t) {
    if (packetType != HCI_EVENT_PACKET) return;
    switch (hci_event_packet_get_type(packet)) {
    case BTSTACK_EVENT_STATE:
        stackReady = btstack_event_state_get_state(packet) == HCI_STATE_WORKING;
        if (stackReady) {
            loadBonds();
            logf("Bluetooth Classic and BLE ready\r\n");
        }
        break;
    case GAP_EVENT_ADVERTISING_REPORT: {
        if (!bleScanning || connecting || quarantine || deletingBonds || approvalActive) break;
        const uint8_t type = gap_event_advertising_report_get_advertising_event_type(packet);
        const uint8_t* data = gap_event_advertising_report_get_data(packet);
        const uint8_t length = gap_event_advertising_report_get_data_length(packet);
        bd_addr_t address;
        gap_event_advertising_report_get_address(packet, address);
        const auto addressType = static_cast<bd_addr_type_t>(
            gap_event_advertising_report_get_address_type(packet));
        const bool hidAdvertisement = isBleHidAdvertisement(data, length);
        const uint32_t now = to_ms_since_boot(get_absolute_time());
        logAdvertisement(address, addressType, type,
                         gap_event_advertising_report_get_rssi(packet),
                         hidAdvertisement, length, data, now);
        if (type != 0 && type != 1 && type != 4) break;
        if (deviceForAddress(address) >= 0 ||
            !bleRetryReady(address, now)) break;
        if (bleBondedAddress(addressType, address)) {
            logf("BLE bonded address found: %s type=%u\r\n", bd_addr_to_str(address),
                 static_cast<unsigned>(addressType));
            gap_stop_scan();
            bleScanning = false;
            bleScanNext = false;
            beginBleConnect(address, addressType);
            break;
        }
        const bool randomAddress = addressType == BD_ADDR_TYPE_LE_RANDOM;
        if (!identityLookupPending && (hidAdvertisement || type == 1 || randomAddress) &&
            elapsed(now, nextIdentityLookup)) {
            identityLookupPending = true;
            lookupHid = hidAdvertisement;
            lookupGeneration = identityGeneration;
            lookupType = addressType;
            memcpy(lookupAddress, address, sizeof(lookupAddress));
            const int result = sm_address_resolution_lookup(addressType, address);
            if (result != 0) identityLookupPending = false;
            if (result != 0 && result != BTSTACK_BUSY) {
                logf("ERROR: BLE identity lookup failed: %d\r\n", result);
            }
            nextIdentityLookup = now + 500;
        }
        break;
    }
    case HCI_EVENT_META_GAP:
        if (hci_event_gap_meta_get_subevent_code(packet) == GAP_SUBEVENT_LE_CONNECTION_COMPLETE) {
            int slot = -1;
            for (size_t i = 0; i < kDevices; ++i) {
                if (devices[i].used && devices[i].pending &&
                    devices[i].transport == Transport::Ble &&
                    devices[i].handle == HCI_CON_HANDLE_INVALID) {
                    slot = static_cast<int>(i);
                    break;
                }
            }
            if (slot < 0) break;
            const uint8_t status = gap_subevent_le_connection_complete_get_status(packet);
            if (status != ERROR_CODE_SUCCESS) {
                logf("ERROR: BLE connection failed: 0x%02x\r\n", status);
                deferBle(devices[slot].address);
                devices[slot] = {};
                connecting = false;
                nextScan = to_ms_since_boot(get_absolute_time()) + 3000;
            } else {
                devices[slot].handle = gap_subevent_le_connection_complete_get_connection_handle(packet);
                logf("BLE link connected for %s; requesting bond security\r\n",
                     bd_addr_to_str(devices[slot].address));
                sm_request_pairing(devices[slot].handle);
            }
        }
        break;
    case HCI_EVENT_DISCONNECTION_COMPLETE: {
        const hci_con_handle_t handle = hci_event_disconnection_complete_get_connection_handle(packet);
        const int slot = deviceForHandle(handle);
        if (slot >= 0) {
            logf("BLE disconnected: %s\r\n", bd_addr_to_str(devices[slot].address));
            if (devices[slot].pending) {
                connecting = false;
                deferBle(devices[slot].address);
            }
            if (pairingTransport == Transport::Ble && pairingHandle == handle) pairing = Pairing::None;
            releaseSlot(slot);
            devices[slot] = {};
            nextScan = to_ms_since_boot(get_absolute_time()) + 1000;
        }
        break;
    }
    case GAP_EVENT_INQUIRY_RESULT: {
        bd_addr_t address;
        gap_event_inquiry_result_get_bd_addr(packet, address);
        const uint32_t cod = gap_event_inquiry_result_get_class_of_device(packet);
        if (!pairingEnabled || deletingBonds || (cod & 0x1f00) != 0x0500 || !(cod & 0xc0) ||
            deviceForAddress(address) >= 0 || candidateValid) break;
        KnownDevice* item = remember(address);
        if (item && elapsed(to_ms_since_boot(get_absolute_time()), item->retryAt)) {
            memcpy(candidate, address, 6);
            candidateValid = true;
        }
        break;
    }
    case GAP_EVENT_INQUIRY_COMPLETE:
        scanning = false;
        bleScanNext = true;
        if (candidateValid && pairingEnabled && !deletingBonds && !approvalActive) {
            candidateValid = false;
            if (classicBonded(candidate)) beginConnect(candidate);
            else requestApproval(Transport::Classic, candidate, BD_ADDR_TYPE_ACL,
                                 to_ms_since_boot(get_absolute_time()));
        }
        nextScan = to_ms_since_boot(get_absolute_time()) + 500;
        break;
    case HCI_EVENT_PIN_CODE_REQUEST:
        pairingTransport = Transport::Classic;
        hci_event_pin_code_request_get_bd_addr(packet, pairingAddress);
        if (!classicPairingAllowed(pairingAddress)) {
            gap_pin_code_negative(pairingAddress);
            break;
        }
        pairing = Pairing::Pin;
        nextPrompt = 0;
        break;
    case HCI_EVENT_USER_PASSKEY_REQUEST:
        pairingTransport = Transport::Classic;
        hci_event_user_passkey_request_get_bd_addr(packet, pairingAddress);
        if (!classicPairingAllowed(pairingAddress)) {
            gap_ssp_passkey_negative(pairingAddress);
            break;
        }
        pairing = Pairing::Passkey;
        nextPrompt = 0;
        break;
    case HCI_EVENT_USER_PASSKEY_NOTIFICATION:
        pairingTransport = Transport::Classic;
        hci_event_user_passkey_notification_get_bd_addr(packet, pairingAddress);
        if (!classicPairingAllowed(pairingAddress)) {
            hci_connection_t* connection = hci_connection_for_bd_addr_and_type(
                pairingAddress, BD_ADDR_TYPE_ACL);
            if (connection) gap_disconnect(connection->con_handle);
            break;
        }
        pairingNumber = hci_event_user_passkey_notification_get_numeric_value(packet);
        pairing = Pairing::Display;
        nextPrompt = 0;
        break;
    case HCI_EVENT_USER_CONFIRMATION_REQUEST:
        pairingTransport = Transport::Classic;
        hci_event_user_confirmation_request_get_bd_addr(packet, pairingAddress);
        if (!classicPairingAllowed(pairingAddress)) {
            gap_ssp_confirmation_negative(pairingAddress);
            break;
        }
        pairingNumber = hci_event_user_confirmation_request_get_numeric_value(packet);
        pairing = Pairing::Confirm;
        nextPrompt = 0;
        break;
    case HCI_EVENT_SIMPLE_PAIRING_COMPLETE:
        pairing = Pairing::None;
        {
            bd_addr_t address;
            hci_event_simple_pairing_complete_get_bd_addr(packet, address);
            const uint8_t status = hci_event_simple_pairing_complete_get_status(packet);
            logf("Classic pairing complete: status 0x%02x, bond %s\r\n", status,
                 status == ERROR_CODE_SUCCESS && classicBonded(address) ? "stored" : "missing");
            if (status == ERROR_CODE_SUCCESS && pairingEnabled &&
                classicBonded(address)) {
                setPairing(false, to_ms_since_boot(get_absolute_time()));
                menu.showStatus();
            }
        }
        break;
    default:
        break;
    }
}

void beginDelete(uint32_t now) {
    if (!stackReady || deletingBonds) {
        logf("ERROR: Bluetooth not ready for bond deletion\r\n");
        return;
    }
    setPairing(false, now);
    deletingBonds = true;
    deleteStarted = now;
    pairing = Pairing::None;
    candidateValid = false;
    gap_discoverable_control(0);
    gap_connectable_control(0);
    if (bleScanning) {
        gap_stop_scan();
        bleScanning = false;
    }
    if (scanning) {
        const int result = gap_inquiry_stop();
        if (result != 0) logf("ERROR: cannot stop inquiry: %d\r\n", result);
    }
    for (auto& device : devices) {
        if (!device.used) continue;
        if (device.transport == Transport::Classic) {
            hid_host_disconnect(device.cid);
        } else if (device.handle == HCI_CON_HANDLE_INVALID) {
            const uint8_t result = gap_connect_cancel();
            if (result) logf("ERROR: BLE connect cancel: 0x%02x\r\n", result);
        }
    }
    state.clearAll();
    queueKeyboard();
    queueMouse({0, 0, 0, 0, 0});
    message = "TRENNEN...";
    menu.showMessage();
    logf("Disconnecting before deleting all bonds\r\n");
}

void manageDelete(uint32_t now) {
    if (!deletingBonds) return;
    hci_con_handle_t handles[kDevices + 4];
    size_t handleCount = 0;
    bool connections = false;
    btstack_linked_list_iterator_t connectionsIterator;
    hci_connections_get_iterator(&connectionsIterator);
    while (btstack_linked_list_iterator_has_next(&connectionsIterator)) {
        const auto* connection = reinterpret_cast<const hci_connection_t*>(
            btstack_linked_list_iterator_next(&connectionsIterator));
        connections = true;
        if (connection->con_handle != HCI_CON_HANDLE_INVALID &&
            connection->state != SEND_DISCONNECT && connection->state != SENT_DISCONNECT &&
            connection->state != RECEIVED_DISCONNECTION_COMPLETE &&
            handleCount < sizeof(handles) / sizeof(handles[0])) {
            handles[handleCount++] = connection->con_handle;
        }
    }
    for (size_t i = 0; i < handleCount; ++i) {
        const uint8_t status = gap_disconnect(handles[i]);
        if (status) logf("ERROR: disconnect failed: 0x%02x\r\n", status);
    }
    bool devicePending = false;
    for (const auto& device : devices) devicePending |= device.used;
    if (connections || devicePending || scanning) {
        if (uint32_t(now - deleteStarted) < 20000) return;
        logf("ERROR: bond deletion aborted: disconnect timed out\r\n");
        message = "TRENNEN FEHLER";
        deletingBonds = false;
        gap_connectable_control(1);
        return;
    }
    btstack_link_key_iterator_t iterator;
    if (!gap_link_key_iterator_init(&iterator)) {
        logf("ERROR: bond deletion aborted: cannot read Classic bonds\r\n");
        message = "LESEN FEHLER";
        deletingBonds = false;
        gap_connectable_control(1);
        return;
    }
    bd_addr_t addresses[kKnownDevices];
    bd_addr_t address;
    link_key_t key;
    link_key_type_t type;
    size_t count = 0;
    bool tooMany = false;
    while (gap_link_key_iterator_get_next(&iterator, address, key, &type)) {
        if (count < kKnownDevices) memcpy(addresses[count++], address, sizeof(address));
        else tooMany = true;
    }
    memset(key, 0, sizeof(key));
    gap_link_key_iterator_done(&iterator);
    if (tooMany) {
        logf("ERROR: bond deletion aborted: too many Classic bonds\r\n");
        message = "LISTE ZU GROSS";
    } else {
        for (size_t i = 0; i < count; ++i) gap_drop_link_key_for_bd_addr(addresses[i]);
        for (int i = 0; i < le_device_db_max_count(); ++i) {
            int addressType;
            sm_key_t irk;
            le_device_db_info(i, &addressType, address, irk);
            if (addressType != BD_ADDR_TYPE_UNKNOWN) le_device_db_remove(i);
            memset(irk, 0, sizeof(irk));
        }
        bool failed = le_device_db_count() != 0;
        for (size_t i = 0; i < count; ++i) failed |= classicBonded(addresses[i]);
        for (auto& item : known) item = {};
        for (auto& item : knownBle) item = {};
        if (failed) {
            message = "LOESCHEN FEHLER";
            logf("ERROR: some bonds could not be deleted\r\n");
        } else {
            message = "ALLE GELOESCHT";
            logf("All Classic and BLE bonds deleted\r\n");
        }
    }
    deletingBonds = false;
    gap_connectable_control(1);
    bleScanNext = true;
    nextScan = now + 1000;
}

int answerConfirmation(bool accept) {
    if (pairing != Pairing::Confirm) return -1;
    int result;
    if (pairingTransport == Transport::Ble) {
        if (accept) {
            sm_numeric_comparison_confirm(pairingHandle);
            result = 0;
        } else {
            sm_bonding_decline(pairingHandle);
            result = 0;
        }
    } else {
        result = accept ? gap_ssp_confirmation_response(pairingAddress)
                        : gap_ssp_confirmation_negative(pairingAddress);
    }
    if (result == 0) pairing = Pairing::None;
    return result;
}

void pairingPrompt(uint32_t now) {
    if (pairing == Pairing::None || !elapsed(now, nextPrompt)) return;
    nextPrompt = now + 3000;
    switch (pairing) {
    case Pairing::Pin:
        logf("Legacy pairing: enter 'pin CODE' in this monitor and on the keyboard\r\n");
        break;
    case Pairing::Passkey:
        logf("Pairing: enter 'pin CODE' in this monitor\r\n");
        break;
    case Pairing::Display:
        logf("Pairing: type %06lu and Enter on the Bluetooth keyboard\r\n",
             static_cast<unsigned long>(pairingNumber));
        break;
    case Pairing::Confirm:
        logf("Pairing: confirm %06lu with 'yes' or reject with 'no'\r\n",
             static_cast<unsigned long>(pairingNumber));
        break;
    default:
        break;
    }
}

void handleCommand() {
    command[commandLength] = 0;
    const uint32_t now = to_ms_since_boot(get_absolute_time());
    if (strcmp(command, "bootsel") == 0) {
        logf("Rebooting into BOOTSEL\r\n");
        reset_usb_boot(0, 0);
    }
    if (strcmp(command, "status") == 0) {
        const int classicBonds = classicBondCount();
        logf("Bluetooth: %s, USB: %s, Classic scan: %s, BLE scan: %s\r\n",
             stackReady ? "ready" : "not ready",
             usb::mounted() ? "mounted" : "not mounted",
             scanning ? "yes" : "no", bleScanning ? "yes" : "no");
        logf("Pairing mode: %s, bond deletion: %s\r\n",
             pairingEnabled ? "on" : "off", deletingBonds ? "in progress" : "no");
        logf("Stored bonds: Classic %d, BLE %d\r\n", classicBonds, le_device_db_count());
        for (const auto& device : devices) {
            if (device.used) {
                logf("Device %s %s: %s\r\n",
                     device.transport == Transport::Ble ? "BLE" : "Classic",
                     bd_addr_to_str(device.address),
                     device.descriptor ? "ready" : "connecting");
                if (device.transport == Transport::Ble) {
                    logf("BLE reports: %lu, keyboard reports: %lu\r\n",
                         static_cast<unsigned long>(device.reports),
                         static_cast<unsigned long>(device.keyboardReports));
                    logf("Nonempty keyboard reports: %lu, USB keyboard reports: %lu\r\n",
                         static_cast<unsigned long>(device.nonemptyKeyboardReports),
                         static_cast<unsigned long>(usbKeyboardReports));
                    logf("Keypress reports: %lu, rollover reports: %lu\r\n",
                         static_cast<unsigned long>(device.keypressReports),
                         static_cast<unsigned long>(device.rolloverReports));
                }
                logf("USB transfers: %lu completed, %lu failed\r\n",
                     static_cast<unsigned long>(usb::completedReports()),
                     static_cast<unsigned long>(usb::failedReports()));
            }
        }
        commandLength = 0;
        return;
    }
    if (strcmp(command, "pair") == 0 || strcmp(command, "pair off") == 0) {
        setPairing(strcmp(command, "pair") == 0, now);
        commandLength = 0;
        return;
    }
    if (strcmp(command, "unpair") == 0) {
        if (deletingBonds) {
            logf("ERROR: bond deletion in progress\r\n");
        } else {
            menu.confirmDelete();
            logf("Delete ALL Classic and BLE bonds? Send 'delete yes' to confirm\r\n");
        }
        commandLength = 0;
        return;
    }
    if (strcmp(command, "delete yes") == 0 && menu.screen() == bridge::Screen::ConfirmDelete) {
        beginDelete(now);
        commandLength = 0;
        return;
    }
    int result = -1;
    if (pairing == Pairing::Pin && strncmp(command, "pin ", 4) == 0 &&
        strlen(command + 4) >= 1 && strlen(command + 4) <= 16) {
        result = gap_pin_code_response(pairingAddress, command + 4);
    } else if (pairing == Pairing::Passkey && strncmp(command, "pin ", 4) == 0 &&
               strlen(command + 4) == 6) {
        uint32_t number = 0;
        bool valid = true;
        for (const char* p = command + 4; *p; ++p) {
            if (*p < '0' || *p > '9') { valid = false; break; }
            number = number * 10 + (*p - '0');
        }
        if (valid) {
            if (pairingTransport == Transport::Ble) {
                sm_passkey_input(pairingHandle, number);
                result = 0;
            } else {
                result = gap_ssp_passkey_response(pairingAddress, number);
            }
        }
    } else if (approvalActive && (strcmp(command, "yes") == 0 || strcmp(command, "no") == 0)) {
        answerApproval(strcmp(command, "yes") == 0, to_ms_since_boot(get_absolute_time()));
        commandLength = 0;
        return;
    } else if (pairing == Pairing::Confirm && strcmp(command, "yes") == 0) {
        result = answerConfirmation(true);
    } else if (pairing == Pairing::Confirm && strcmp(command, "no") == 0) {
        result = answerConfirmation(false);
    }
    if (result == 0) {
        pairing = Pairing::None;
        logf("Pairing response sent\r\n");
    } else {
        logf("ERROR: invalid command or pairing response failed (%d)\r\n", result);
    }
    commandLength = 0;
}

void userInterface(uint32_t now) {
    const bridge::ButtonAction action = button.update(display::pressed(), now);
    if (approvalActive) {
        if (action == bridge::ButtonAction::Ok) answerApproval(true, now);
    } else if (pairing == Pairing::Confirm) {
        if (action == bridge::ButtonAction::Ok) {
            const int result = answerConfirmation(true);
            if (result) logf("ERROR: pairing confirmation failed: %d\r\n", result);
        }
    } else if (action != bridge::ButtonAction::None && !deletingBonds) {
        const auto result = menu.update(action);
        if (result == bridge::MenuAction::TogglePairing) {
            setPairing(!pairingEnabled, now);
            if (pairingEnabled) menu.showPairing();
        }
        if (result == bridge::MenuAction::DeleteBonds) beginDelete(now);
    }
    if (menu.screen() == bridge::Screen::Pairing && !pairingEnabled)
        menu.showStatus();
    char line0[22] = {}, line1[22] = {}, line2[22] = {}, line3[22] = {};
    bool home = false;
    uint8_t connectedCount = 0;
    if (approvalActive) {
        snprintf(line0, sizeof(line0), "NEUES GERAET");
        snprintf(line1, sizeof(line1), "%s", bd_addr_to_str(approvalAddress));
        snprintf(line2, sizeof(line2), "KURZ: JA");
        snprintf(line3, sizeof(line3), "USB: NEIN");
    } else if (pairing != Pairing::None) {
        snprintf(line0, sizeof(line0), "KOPPLUNG");
        if (pairing == Pairing::Confirm || pairing == Pairing::Display)
            snprintf(line1, sizeof(line1), "CODE: %06lu", static_cast<unsigned long>(pairingNumber));
        else snprintf(line1, sizeof(line1), "PIN PER USB EINGEBEN");
        if (pairing == Pairing::Confirm) {
            snprintf(line2, sizeof(line2), "KURZ: JA");
            snprintf(line3, sizeof(line3), "USB: NEIN");
        } else if (pairing == Pairing::Display) {
            snprintf(line2, sizeof(line2), "AM GERAET EINGEBEN");
        }
    } else if (menu.screen() == bridge::Screen::Status) {
        for (const auto& device : devices)
            if (device.used && device.descriptor) ++connectedCount;
        home = true;
    } else if (menu.screen() == bridge::Screen::Pairing) {
        const uint32_t remaining = pairingEnabled && !elapsed(now, pairingUntil)
            ? (pairingUntil - now + 999) / 1000 : 0;
        snprintf(line0, sizeof(line0), "KOPPLUNG AKTIV");
        snprintf(line1, sizeof(line1), "SUCHE: %lu SEK",
                 static_cast<unsigned long>(remaining));
        snprintf(line2, sizeof(line2), "KURZ: STOPP");
    } else if (menu.screen() == bridge::Screen::Menu) {
        snprintf(line0, sizeof(line0), "MENUE");
        snprintf(line1, sizeof(line1), "%s%s", menu.item() == 0 ? ">" : " ",
                 pairingEnabled ? "PAIR STOPPEN" : "KOPPELN");
        snprintf(line2, sizeof(line2), "%sALLE ENTKOPPELN", menu.item() == 1 ? ">" : " ");
        snprintf(line3, sizeof(line3), "%sZURUECK", menu.item() == 2 ? ">" : " ");
    } else if (menu.screen() == bridge::Screen::ConfirmDelete) {
        snprintf(line0, sizeof(line0), "ALLE ENTKOPPELN");
        snprintf(line1, sizeof(line1), "SICHER?");
        snprintf(line2, sizeof(line2), "%sNEIN", !menu.yes() ? ">" : " ");
        snprintf(line3, sizeof(line3), "%sJA", menu.yes() ? ">" : " ");
    } else {
        snprintf(line0, sizeof(line0), "%s", message);
        snprintf(line2, sizeof(line2), "%s", deletingBonds ? "BITTE WARTEN" : "KURZ: OK");
    }
    const char* lines[] = {line0, line1, line2, line3};
    if (home) display::updateHome(now, connectedCount);
    else display::update(now, lines);
}

void serialInput() {
    static bool wasConnected = false;
    const bool connected = usb::serialConnected();
    if (connected && !wasConnected) {
        logf("Bluetooth2HID started. Type 'status' for connection state.\r\n");
        nextPrompt = 0;
    }
    wasConnected = connected;
    int value;
    while ((value = usb::read()) >= 0) {
        if (value == '\r' || value == '\n') {
            if (commandLength) handleCommand();
        } else if (value >= 32 && value <= 126 && commandLength < sizeof(command) - 1) {
            command[commandLength++] = static_cast<char>(value);
        } else if (commandLength == sizeof(command) - 1) {
            commandLength = 0;
            logf("ERROR: command too long\r\n");
        }
    }
}

void usbOutput() {
    const bool mounted = usb::mounted();
    if (!mounted) {
        queueHead = queueCount = 0;
    } else if (!wasMounted) {
        queueKeyboard();
        queueMouse({state.buttons(), 0, 0, 0, 0});
        logf("Bluetooth2HID: USB connected\r\n");
    }
    wasMounted = mounted;
    if (!usb::ready() || !queueCount) return;
    const UsbEvent& event = queue[queueHead];
    const bool sent = event.kind == Kind::Keyboard
        ? usb::sendKeyboard(event.keyboard.modifiers, event.keyboard.keys)
        : usb::sendMouse(event.mouse.buttons, event.mouse.x, event.mouse.y, event.mouse.wheel);
    if (sent) {
        if (event.kind == Kind::Keyboard) ++usbKeyboardReports;
        queueHead = (queueHead + 1) % kQueueSize;
        --queueCount;
    } else {
        logf("ERROR: USB HID report failed; retrying\r\n");
    }
}

void manageBluetooth(uint32_t now) {
    if (!stackReady) return;
    if (pairingEnabled && elapsed(now, pairingUntil)) setPairing(false, now);
    if (approvalActive && elapsed(now, approvalUntil)) answerApproval(false, now);
    if (deletingBonds) {
        manageDelete(now);
        return;
    }
    if (overflow) {
        logf("ERROR: USB queue overflow; releasing input and disconnecting\r\n");
        queueHead = queueCount = 0;
        state.clearAll();
        queueKeyboard();
        queueMouse({0, 0, 0, 0, 0});
        for (auto& device : devices) {
            if (!device.used) continue;
            if (device.transport == Transport::Classic) {
                hid_host_disconnect(device.cid);
            } else if (device.handle != HCI_CON_HANDLE_INVALID) {
                gap_disconnect(device.handle);
            } else {
                gap_connect_cancel();
            }
        }
        overflow = false;
        return;
    }
    if (quarantine) {
        for (const auto& device : devices) {
            if (device.used) return;
        }
        quarantine = false;
    }
    for (auto& device : devices) {
        if (device.used && device.pending && elapsed(now, device.started + kConnectTimeoutMs)) {
            logf("ERROR: HID connection timed out\r\n");
            if (device.transport == Transport::Classic) {
                defer(device.address);
                hid_host_disconnect(device.cid);
            } else if (device.handle != HCI_CON_HANDLE_INVALID) {
                gap_disconnect(device.handle);
            } else {
                gap_connect_cancel();
            }
            device.started = now;
        }
    }
    if (bleScanning) {
        if (!elapsed(now, bleScanEnd)) return;
        gap_stop_scan();
        bleScanning = false;
        bleScanNext = false;
        nextScan = now + 250;
    }
    if (scanning || connecting || approvalActive || freeDevice() < 0 || !elapsed(now, nextScan)) return;
    for (auto& item : known) {
        if (item.used && classicBonded(item.address) &&
            deviceForAddress(item.address) < 0 && elapsed(now, item.retryAt)) {
            item.retryAt = now + kRetryMs;
            beginConnect(item.address);
            return;
        }
    }
    if (bleScanNext || !pairingEnabled) {
        gap_set_scan_parameters(1, 48, 48);
        gap_start_scan();
        bleScanning = true;
        bleScanEnd = now + kBleScanMs;
        return;
    }
    candidateValid = false;
    const int status = gap_inquiry_start(3);
    if (status == 0) {
        scanning = true;
    } else {
        logf("ERROR: Bluetooth inquiry failed: %d\r\n", status);
        nextScan = now + 3000;
    }
}

}  // namespace

int main() {
    usb::init();
    display::init();
    if (cyw43_arch_init() != 0) {
        uint32_t lastLog = 0;
        while (true) {
            usb::poll();
            const uint32_t now = to_ms_since_boot(get_absolute_time());
            serialInput();
            userInterface(now);
            if (elapsed(now, lastLog + 3000)) {
                usb::log("ERROR: wireless module initialization failed\r\n");
                lastLog = now;
            }
            sleep_ms(1);
        }
    }
    l2cap_init();
    sm_init();
    sm_set_secure_connections_only_mode(false);
    sm_set_io_capabilities(IO_CAPABILITY_DISPLAY_YES_NO);
    sm_set_authentication_requirements(SM_AUTHREQ_SECURE_CONNECTION | SM_AUTHREQ_BONDING);
    gatt_client_init();
    hids_host_init(bleDescriptors, sizeof(bleDescriptors));
    smRegistration.callback = securityEvent;
    sm_add_event_handler(&smRegistration);
    hid_host_init(descriptors, sizeof(descriptors));
    hid_host_register_packet_handler(hidEvent);
    hciRegistration.callback = hciEvent;
    hci_add_event_handler(&hciRegistration);
    gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_SNIFF_MODE |
                                         LM_LINK_POLICY_ENABLE_ROLE_SWITCH);
    hci_set_master_slave_policy(HCI_ROLE_MASTER);
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_DISPLAY_YES_NO);
    gap_ssp_set_authentication_requirement(SSP_IO_AUTHREQ_MITM_PROTECTION_REQUIRED_GENERAL_BONDING);
    gap_set_bondable_mode(0);
    gap_discoverable_control(0);
    hci_set_inquiry_mode(INQUIRY_MODE_RSSI_AND_EIR);
    hci_power_control(HCI_POWER_ON);
    while (true) {
        cyw43_arch_poll();
        usb::poll();
        serialInput();
        const uint32_t now = to_ms_since_boot(get_absolute_time());
        pairingPrompt(now);
        manageBluetooth(now);
        userInterface(now);
        usbOutput();
        sleep_ms(1);
    }
}
