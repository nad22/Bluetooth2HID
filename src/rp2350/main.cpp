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
#include "bridge_usb.h"

namespace {

constexpr size_t kDevices = bridge::kMaxDevices;
constexpr size_t kQueueSize = 128;
constexpr uint32_t kRetryMs = 30000;
constexpr uint32_t kConnectTimeoutMs = 30000;
constexpr uint32_t kBleScanMs = 5000;
constexpr size_t kKnownDevices = 16;

enum class Transport : uint8_t { Classic, Ble };

struct Device {
    bool used = false;
    bool pending = false;
    bool descriptor = false;
    bool hidStarted = false;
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
bool connecting = false;
bool candidateValid = false;
bd_addr_t candidate;
uint32_t nextScan = 0;
uint8_t descriptors[4096];
uint8_t bleDescriptors[4096];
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

void defer(const bd_addr_t address) {
    KnownDevice* item = remember(address);
    if (item) item->retryAt = to_ms_since_boot(get_absolute_time()) + kRetryMs;
}

bool bleRetryReady(const bd_addr_t address, uint32_t now) {
    for (const auto& item : knownBle) {
        if (item.used && memcmp(item.address, address, 6) == 0) {
            return elapsed(now, item.retryAt);
        }
    }
    return true;
}

void deferBle(const bd_addr_t address) {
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
    target->retryAt = to_ms_since_boot(get_absolute_time()) + kRetryMs;
}

void beginConnect(const bd_addr_t address) {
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
    if (quarantine) return;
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
        int slot = freeDevice();
        if (hid_subevent_incoming_connection_get_status(packet) != ERROR_CODE_SUCCESS ||
            slot < 0 || connecting || quarantine) {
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
    if (slot < 0 || connecting || deviceForAddress(address) >= 0) return;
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
    case SM_EVENT_JUST_WORKS_REQUEST:
        sm_just_works_confirm(sm_event_just_works_request_get_handle(packet));
        logf("BLE Just Works pairing accepted\r\n");
        break;
    case SM_EVENT_NUMERIC_COMPARISON_REQUEST:
        pairing = Pairing::Confirm;
        pairingTransport = Transport::Ble;
        pairingHandle = sm_event_numeric_comparison_request_get_handle(packet);
        pairingNumber = sm_event_numeric_comparison_request_get_passkey(packet);
        nextPrompt = 0;
        break;
    case SM_EVENT_PASSKEY_DISPLAY_NUMBER:
        pairing = Pairing::Display;
        pairingTransport = Transport::Ble;
        pairingHandle = sm_event_passkey_display_number_get_handle(packet);
        pairingNumber = sm_event_passkey_display_number_get_passkey(packet);
        nextPrompt = 0;
        break;
    case SM_EVENT_PASSKEY_INPUT_NUMBER:
        pairing = Pairing::Passkey;
        pairingTransport = Transport::Ble;
        pairingHandle = sm_event_passkey_input_number_get_handle(packet);
        nextPrompt = 0;
        break;
    case SM_EVENT_PAIRING_COMPLETE:
        pairing = Pairing::None;
        if (sm_event_pairing_complete_get_status(packet) != ERROR_CODE_SUCCESS) {
            logf("ERROR: BLE pairing reason: 0x%02x\r\n",
                 sm_event_pairing_complete_get_reason(packet));
        }
        bleStartHid(sm_event_pairing_complete_get_handle(packet),
                    sm_event_pairing_complete_get_status(packet));
        break;
    case SM_EVENT_REENCRYPTION_COMPLETE:
        bleStartHid(sm_event_reencryption_complete_get_handle(packet),
                    sm_event_reencryption_complete_get_status(packet));
        break;
    case SM_EVENT_IDENTITY_RESOLVING_SUCCEEDED:
        if (bleScanning && !connecting && !quarantine &&
            sm_event_identity_resolving_succeeded_get_handle(packet) == 0) {
            bd_addr_t address;
            sm_event_identity_resolving_succeeded_get_address(packet, address);
            if (deviceForAddress(address) >= 0 ||
                !bleRetryReady(address, to_ms_since_boot(get_absolute_time()))) break;
            const auto type = static_cast<bd_addr_type_t>(
                sm_event_identity_resolving_succeeded_get_addr_type(packet));
            gap_stop_scan();
            bleScanning = false;
            bleScanNext = false;
            beginBleConnect(address, type);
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
        if (!bleScanning || connecting || quarantine) break;
        const uint8_t type = gap_event_advertising_report_get_advertising_event_type(packet);
        if (type != 0 && type != 1 && type != 4) break;
        const uint8_t* data = gap_event_advertising_report_get_data(packet);
        const uint8_t length = gap_event_advertising_report_get_data_length(packet);
        bd_addr_t address;
        gap_event_advertising_report_get_address(packet, address);
        if (deviceForAddress(address) >= 0 ||
            !bleRetryReady(address, to_ms_since_boot(get_absolute_time()))) break;
        const auto addressType = static_cast<bd_addr_type_t>(
            gap_event_advertising_report_get_address_type(packet));
        if (!isBleHidAdvertisement(data, length)) {
            const uint32_t now = to_ms_since_boot(get_absolute_time());
            if (type == 1 && elapsed(now, nextIdentityLookup)) {
                const int result = sm_address_resolution_lookup(addressType, address);
                if (result != 0 && result != BTSTACK_BUSY) {
                    logf("ERROR: BLE identity lookup failed: %d\r\n", result);
                }
                nextIdentityLookup = now + 500;
            }
            break;
        }
        gap_stop_scan();
        bleScanning = false;
        bleScanNext = false;
        beginBleConnect(address, addressType);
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
        if ((cod & 0x1f00) != 0x0500 || !(cod & 0xc0) ||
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
        if (candidateValid) {
            candidateValid = false;
            beginConnect(candidate);
        }
        nextScan = to_ms_since_boot(get_absolute_time()) + 500;
        break;
    case HCI_EVENT_PIN_CODE_REQUEST:
        pairingTransport = Transport::Classic;
        hci_event_pin_code_request_get_bd_addr(packet, pairingAddress);
        pairing = Pairing::Pin;
        nextPrompt = 0;
        break;
    case HCI_EVENT_USER_PASSKEY_REQUEST:
        pairingTransport = Transport::Classic;
        hci_event_user_passkey_request_get_bd_addr(packet, pairingAddress);
        pairing = Pairing::Passkey;
        nextPrompt = 0;
        break;
    case HCI_EVENT_USER_PASSKEY_NOTIFICATION:
        pairingTransport = Transport::Classic;
        hci_event_user_passkey_notification_get_bd_addr(packet, pairingAddress);
        pairingNumber = hci_event_user_passkey_notification_get_numeric_value(packet);
        pairing = Pairing::Display;
        nextPrompt = 0;
        break;
    case HCI_EVENT_USER_CONFIRMATION_REQUEST:
        pairingTransport = Transport::Classic;
        hci_event_user_confirmation_request_get_bd_addr(packet, pairingAddress);
        pairingNumber = hci_event_user_confirmation_request_get_numeric_value(packet);
        pairing = Pairing::Confirm;
        nextPrompt = 0;
        break;
    case HCI_EVENT_SIMPLE_PAIRING_COMPLETE:
        pairing = Pairing::None;
        logf("Pairing complete: status 0x%02x\r\n",
             hci_event_simple_pairing_complete_get_status(packet));
        break;
    default:
        break;
    }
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
    if (strcmp(command, "bootsel") == 0) {
        logf("Rebooting into BOOTSEL\r\n");
        reset_usb_boot(0, 0);
    }
    if (strcmp(command, "status") == 0) {
        logf("Bluetooth: %s, USB: %s, Classic scan: %s, BLE scan: %s\r\n",
             stackReady ? "ready" : "not ready",
             usb::mounted() ? "mounted" : "not mounted",
             scanning ? "yes" : "no", bleScanning ? "yes" : "no");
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
    } else if (pairing == Pairing::Confirm && strcmp(command, "yes") == 0) {
        if (pairingTransport == Transport::Ble) {
            sm_numeric_comparison_confirm(pairingHandle);
            result = 0;
        } else {
            result = gap_ssp_confirmation_response(pairingAddress);
        }
    } else if (pairing == Pairing::Confirm && strcmp(command, "no") == 0) {
        if (pairingTransport == Transport::Ble) {
            result = gap_disconnect(pairingHandle);
        } else {
            result = gap_ssp_confirmation_negative(pairingAddress);
        }
    }
    if (result == 0) {
        pairing = Pairing::None;
        logf("Pairing response sent\r\n");
    } else {
        logf("ERROR: invalid command or pairing response failed (%d)\r\n", result);
    }
    commandLength = 0;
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
    if (scanning || connecting || freeDevice() < 0 || !elapsed(now, nextScan)) return;
    for (auto& item : known) {
        if (item.used && deviceForAddress(item.address) < 0 && elapsed(now, item.retryAt)) {
            item.retryAt = now + kRetryMs;
            beginConnect(item.address);
            return;
        }
        if (bleScanNext) {
            gap_set_scan_parameters(1, 48, 48);
            gap_start_scan();
            bleScanning = true;
            bleScanEnd = now + kBleScanMs;
            return;
        }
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
    if (cyw43_arch_init() != 0) {
        uint32_t lastLog = 0;
        while (true) {
            usb::poll();
            const uint32_t now = to_ms_since_boot(get_absolute_time());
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
    gap_discoverable_control(1);
    hci_set_inquiry_mode(INQUIRY_MODE_RSSI_AND_EIR);
    hci_power_control(HCI_POWER_ON);
    while (true) {
        cyw43_arch_poll();
        usb::poll();
        serialInput();
        const uint32_t now = to_ms_since_boot(get_absolute_time());
        pairingPrompt(now);
        manageBluetooth(now);
        usbOutput();
        sleep_ms(1);
    }
}
