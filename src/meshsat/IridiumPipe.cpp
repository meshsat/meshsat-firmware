#include "meshsat/IridiumPipe.h"

#if MESHSAT_IRIDIUM

#include "NodeDB.h"
#include "Power.h"
#include "PowerFSM.h"
#include "PowerStatus.h"
#include "mesh/Throttle.h"
#include "meshsat/BleWatchdog.h"
#include "meshsat/ChargeGuardThread.h"
#include "meshsat/DownReason.h"
#include "meshsat/IridiumImtModule.h"
#include "meshsat/IridiumModule.h"
#include "meshsat/NodeControl.h"
#include "sleep.h"

#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <HardwareSerial.h>
#include <Preferences.h>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <driver/gpio.h>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>
#include <host/ble_store.h>
#include <services/gatt/ble_svc_gatt.h>

// Holds several AT+SBDWB payloads (340 bytes + checksum each) plus their command lines.
static constexpr size_t INCOMING_BYTES = 2048;
#if MESHSAT_IRIDIUM_JSPR
// A JSPR segment line carries up to 1446 bytes as base64.
static constexpr size_t UART_RX_BUFFER_BYTES = 4096;
// Prototype guard with four wires: the 9704 takes no voltage on its inputs before it has booted, and
// without I_BTD nothing says when that is. Ground Control gives about 25 s of supercapacitor charge
// on V_BATT; the rest is margin, not a vendor bound. Counted from the supply enable.
static constexpr uint32_t JSPR_BOOT_WAIT_MS = 60 * 1000UL;
// Cell thresholds for the modem's supply, in mV, with hysteresis. Placeholders until the bench sets
// them (MESHSAT-1507): DC5 is a 3.7 V buck, the 9704's V_BATT floor is 3.6 V, and the rail follows
// the cell below about 3.8 V. A variant may override both.
#ifndef MESHSAT_IRIDIUM_CELL_ON_MV
#define MESHSAT_IRIDIUM_CELL_ON_MV 3800
#endif
#ifndef MESHSAT_IRIDIUM_CELL_OFF_MV
#define MESHSAT_IRIDIUM_CELL_OFF_MV 3700
#endif
static constexpr uint32_t CELL_SAMPLE_MS = 5 * 1000UL;
// Sustained readings before the supply changes: 30 s above the on-threshold, 15 s below the off-threshold.
static constexpr uint8_t CELL_OK_SAMPLES = 6;
static constexpr uint8_t CELL_LOW_SAMPLES = 3;
// After the supply goes off, time for the 9704's own shutdown on its supercapacitors before power may return.
static constexpr uint32_t MIN_OFF_MS = 30 * 1000UL;
// Four-wire readiness probe while nobody owns the modem: one GET apiVersion, the UART closed again
// between misses so the inputs are high-impedance, never a power cycle.
static constexpr uint32_t PROBE_REPLY_MS = 10 * 1000UL;
static constexpr uint32_t PROBE_INTERVAL_MIN_MS = 60 * 1000UL;
static constexpr uint32_t PROBE_INTERVAL_MAX_MS = 10 * 60 * 1000UL;
static constexpr uint32_t PROBE_MISSES_TO_FAULT = 5;
// In a fault the modem is asked again at this interval, with no power cycle (MESHSAT-1943).
static constexpr uint32_t FAULT_PROBE_INTERVAL_MS = 10 * 60 * 1000UL;
#ifdef MESHSAT_IRIDIUM_BOOTED_PIN
// With I_BTD wired, a start that never reads booted within this time is a fault.
static constexpr uint32_t BOOTED_WAIT_MAX_MS = 3 * JSPR_BOOT_WAIT_MS;
#endif
// How many messages the 9704 holds, as the pipe saw them go in and come to a final status, kept across a
// software reset like the I_EN level. Whether the modem keeps its queue through its own restart is not known.
struct IridiumQueueMemory {
    uint32_t magic;
    uint32_t inModem;
};
static constexpr uint32_t QUEUE_MEMORY_MAGIC = 0x4D4F5131; // "MOQ1"
static RTC_NOINIT_ATTR IridiumQueueMemory queueMemory;
#ifdef MESHSAT_IRIDIUM_ENABLE_PIN
// After I_EN goes low the 9704 shuts down on its supercapacitors and I_BTD low confirms it. A shutdown that is
// not confirmed is logged at this interval, and I_EN stays low (Ground Control: never high again before I_BTD is low).
static constexpr uint32_t SHUTDOWN_WARN_MS = 5 * 60 * 1000UL;
// The level last commanded on I_EN, kept across a warm reset (software, panic, watchdog) so the boot knows the
// modem's phase. A power-on or brownout reset clears it, and then the 9704's own pull-up has started the modem.
// The pad itself is held through a reset (gpio_hold_en), so the modem sees no edge while the MCU restarts.
struct IridiumEnableMemory {
    uint32_t magic;
    uint8_t level;
};
static constexpr uint32_t ENABLE_MEMORY_MAGIC = 0x49454E31; // "IEN1"
static RTC_NOINIT_ATTR IridiumEnableMemory enableMemory;
#ifndef MESHSAT_IRIDIUM_BOOTED_PIN
#error "MESHSAT_IRIDIUM_ENABLE_PIN without MESHSAT_IRIDIUM_BOOTED_PIN: Ground Control's sequence needs I_BTD"
#endif
#endif
#else
static constexpr size_t UART_RX_BUFFER_BYTES = 1024;
#endif
static constexpr size_t UART_TX_BUFFER_BYTES = 512;
static constexpr size_t COPY_CHUNK_BYTES = 128;
// The 9603 takes at most 340 bytes in AT+SBDWB.
static constexpr long MO_PAYLOAD_MAX_BYTES = 340;

static constexpr size_t ATT_HEADER_BYTES = 3;
static constexpr size_t DEFAULT_NOTIFY_BYTES = 20;
static constexpr size_t MAX_NOTIFY_BYTES = 244;
static constexpr int MAX_NOTIFIES_PER_RUN = 4;

static constexpr int32_t BUSY_INTERVAL_MS = 5;
static constexpr int32_t IDLE_INTERVAL_MS = 20;

// CCCD bit 0: notifications enabled.
static constexpr uint16_t CCCD_NOTIFY = 0x0001;

// A phone that unsubscribes and comes back within this window keeps the modem without a release.
static constexpr uint32_t RELEASE_DEBOUNCE_MS = 2 * 1000UL;
// An SBDIX answers within 90 s or not at all (Bridge and Android use 90 and 95 s).
static constexpr uint32_t SESSION_CAP_MS = 95 * 1000UL;
static constexpr uint32_t DROP_LOG_INTERVAL_MS = 10 * 1000UL;

// Free AT probe while nobody owns the modem; three misses power-cycle the supply where there is one.
static constexpr uint32_t HEALTH_INTERVAL_MS = 10 * 60 * 1000UL;
static constexpr uint32_t HEALTH_FIRST_DELAY_MS = 30 * 1000UL;
static constexpr uint32_t HEALTH_REPLY_MS = 3 * 1000UL;
static constexpr uint32_t HEALTH_MISSES_TO_CYCLE = 3;
// Iridium 9603 developer's guide 3.2.1: off for at least 2 s; it answers about 10 s after power.
static constexpr uint32_t POWER_CYCLE_OFF_MS = 2 * 1000UL;
static constexpr uint32_t FLUSH_MS = 200;

static IridiumPipe *pipeInstance = nullptr;
// NimBLE drops a notification it has no buffer for, so a chunk is kept until it was accepted.
static uint8_t pendingChunk[MAX_NOTIFY_BYTES];
static size_t pendingLength = 0;
static bool notifyFailed = false;
static HardwareSerial modemUart(MESHSAT_IRIDIUM_UART_NUM);
static BLEServer *bleServer = nullptr;
static BLECharacteristic *txCharacteristic = nullptr;
static BLECharacteristic *statusCharacteristic = nullptr;
static BLECharacteristic *statsCharacteristic = nullptr;
static constexpr uint32_t STATS_NOTIFY_INTERVAL_MS = 2 * 1000UL;

static StaticStreamBuffer_t incomingControl;
static uint8_t incomingStorage[INCOMING_BYTES + 1];
static StreamBufferHandle_t incoming = nullptr;

class IridiumPipeRxCallbacks : public BLECharacteristicCallbacks
{
    void onWrite(BLECharacteristic *characteristic) override
    {
        if (pipeInstance)
            pipeInstance->onPhoneWrite(characteristic->getData(), characteristic->getLength());
    }
};

class IridiumPipeTxCallbacks : public BLECharacteristicCallbacks
{
    void onSubscribe(BLECharacteristic *characteristic, ble_gap_conn_desc *desc, uint16_t subValue) override
    {
        (void)characteristic;
        if (pipeInstance && desc)
            pipeInstance->onPhoneSubscribe(desc->conn_handle, (subValue & CCCD_NOTIFY) != 0);
    }

    // Runs synchronously inside notify(), on the calling thread.
    void onStatus(BLECharacteristic *characteristic, Status status, uint32_t code) override
    {
        (void)characteristic;
        (void)code;
        if (status == Status::ERROR_GATT)
            notifyFailed = true;
    }
};

class IridiumPipePassCallbacks : public BLECharacteristicCallbacks
{
    void onWrite(BLECharacteristic *characteristic) override
    {
        if (pipeInstance)
            pipeInstance->onPassWrite(characteristic->getData(), characteristic->getLength());
    }
};

class IridiumPipeControlCallbacks : public BLECharacteristicCallbacks
{
    void onWrite(BLECharacteristic *characteristic) override
    {
        if (pipeInstance)
            pipeInstance->onControlWrite(characteristic->getData(), characteristic->getLength());
    }
};

// NimBLE makes room in a full store by deleting the oldest bond; that phone must then pair again.
class IridiumPipeStoreCallbacks : public BLEDeviceCallbacks
{
    int onStoreStatus(struct ble_store_status_event *event, void *arg) override
    {
        if (event && event->event_code == BLE_STORE_EVENT_OVERFLOW)
            LOG_WARN("MeshSat Iridium: Bluetooth store full (object type %d), the oldest bond is removed",
                     event->overflow.obj_type);
        return BLEDeviceCallbacks::onStoreStatus(event, arg);
    }
};

static IridiumPipeRxCallbacks rxCallbacks;
static IridiumPipeTxCallbacks txCallbacks;
static IridiumPipePassCallbacks passCallbacks;
static IridiumPipeControlCallbacks controlCallbacks;
static IridiumPipeStoreCallbacks storeCallbacks;

IridiumPipe::IridiumPipe() : concurrency::OSThread("IridiumPipe")
{
    nextHealthDelayMs = HEALTH_FIRST_DELAY_MS;
    lastHealthMs = millis();
}

void IridiumPipe::begin()
{
    if (pipeInstance)
        return;
    meshsat::loadDownReason();
    meshsat::loadNodeControl();
#if defined(MESHSAT_CHARGE_GUARD) && defined(HAS_PMU)
    meshsat::startChargeGuard();
#endif
    incoming = xStreamBufferCreateStatic(INCOMING_BYTES, 1, incomingStorage, &incomingControl);
    pipeInstance = new IridiumPipe();
    pipeInstance->deepSleepObserver.observe(&notifyDeepSleep);
#if MESHSAT_IRIDIUM_JSPR
    if (queueMemory.magic == QUEUE_MEMORY_MAGIC && queueMemory.inModem <= 99) {
        pipeInstance->stat.moInModem = queueMemory.inModem;
        if (queueMemory.inModem > 0)
            LOG_INFO("MeshSat Iridium: %u message(s) in the modem before the reset, still counted",
                     (unsigned)queueMemory.inModem);
    } else {
        queueMemory.magic = QUEUE_MEMORY_MAGIC;
        queueMemory.inModem = 0;
    }
    // Inputs stay high-impedance (UART0 owns GPIO43 after reset) until the modem has booted.
    pinMode(MESHSAT_IRIDIUM_TX_PIN, INPUT);
    pinMode(MESHSAT_IRIDIUM_RX_PIN, INPUT);
#ifdef MESHSAT_IRIDIUM_BOOTED_PIN
    pinMode(MESHSAT_IRIDIUM_BOOTED_PIN, INPUT);
#endif
#ifdef MESHSAT_IRIDIUM_ENABLE_PIN
    // The cell is on V_BATT and I_EN is the switch: the shutdown check decides from the phase before the reset.
    pipeInstance->resumeEnableAtBoot(millis());
#ifdef MESHSAT_PANEL_BUTTON_PIN
    pipeInstance->restoreArming(millis());
#endif
#else
    // A warm reboot keeps the rail on and the modem may be mid-start: the guard runs again, nothing is toggled.
    bool railOn = false;
#ifdef MESHSAT_IRIDIUM_DCDC5_MV
    railOn = PMU && PMU->isPowerChannelEnable(XPOWERS_DCDC5);
#endif
    if (railOn)
        pipeInstance->startModem(millis(), true);
    else
        LOG_INFO("MeshSat Iridium: modem supply off at boot; on once the cell allows it (on at %d mV, off at %d mV)",
                 MESHSAT_IRIDIUM_CELL_ON_MV, MESHSAT_IRIDIUM_CELL_OFF_MV);
#endif
#else
    pipeInstance->powerModem(true);
    pipeInstance->openUart();
#endif

    // Service Changed bookkeeping: after a table change, announce for the next boots.
    Preferences prefs;
    if (prefs.begin("meshsat", false)) {
        uint32_t left = prefs.getUInt("gattLeft", 0);
        if (prefs.getUInt("gattVer", 0) != GATT_TABLE_VERSION) {
            prefs.putUInt("gattVer", GATT_TABLE_VERSION);
            left = SERVICE_CHANGED_BOOTS;
        } else if (left > 0) {
            left--;
        }
        prefs.putUInt("gattLeft", left);
        prefs.end();
        pipeInstance->announceServiceChanged = left > 0;
        if (left > 0)
            LOG_INFO("MeshSat Iridium: GATT table version %u, Service Changed announced on authenticated links for %u more boots",
                     (unsigned)GATT_TABLE_VERSION, (unsigned)left);
    }
}

void IridiumPipe::onAuthenticated(uint16_t connHandle)
{
    (void)connHandle;
    if (!announceServiceChanged)
        return;
    // Indicate the whole range: a bonded phone then drops its cached table and discovers again.
    ble_svc_gatt_changed(0x0001, 0xFFFF);
    LOG_INFO("MeshSat Iridium: Service Changed indicated to the new link");
}

IridiumPipe *IridiumPipe::instance()
{
    return pipeInstance;
}

void IridiumPipe::setupBleService(BLEServer *server, bool requireEncryption)
{
    bleServer = server;
    BLEDevice::setDeviceCallbacks(&storeCallbacks);

    uint32_t rxProperties = BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR;
    uint32_t txProperties = BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_READ;
    if (requireEncryption) {
        rxProperties |= BLECharacteristic::PROPERTY_WRITE_AUTHEN | BLECharacteristic::PROPERTY_WRITE_ENC;
        txProperties |= BLECharacteristic::PROPERTY_READ_AUTHEN | BLECharacteristic::PROPERTY_READ_ENC;
    }

    BLEService *service = server->createService(SERVICE_UUID);
    BLECharacteristic *rx = service->createCharacteristic(RX_UUID, rxProperties);
    rx->setCallbacks(&rxCallbacks);
    txCharacteristic = service->createCharacteristic(TX_UUID, txProperties);
    txCharacteristic->setCallbacks(&txCallbacks);
    statusCharacteristic = service->createCharacteristic(STATUS_UUID, txProperties);
    const uint8_t owner = pipeInstance ? static_cast<uint8_t>(pipeInstance->owner()) : 0;
    uint8_t status[STATUS_BYTES] = {CONTRACT_VERSION, owner};
    if (STATUS_BYTES >= 4) {
        status[2] = 0;
        status[3] = 0xFF;
    }
    statusCharacteristic->setValue(status, sizeof(status));
    // Contract v2, additive: STATS (read + notify) and PASS (write).
    statsCharacteristic = service->createCharacteristic(STATS_UUID, txProperties);
    uint8_t emptyStats[STATS_BYTES] = {0};
    emptyStats[0] = STATS_VERSION;
    statsCharacteristic->setValue(emptyStats, sizeof(emptyStats));
    BLECharacteristic *pass = service->createCharacteristic(PASS_UUID, rxProperties);
    pass->setCallbacks(&passCallbacks);
    // Additive (MESHSAT-1671): the owner's LED and screen switches.
    BLECharacteristic *control = service->createCharacteristic(CONTROL_UUID, rxProperties);
    control->setCallbacks(&controlCallbacks);
    if (pipeInstance)
        pipeInstance->lastStatsMs = 0;
    service->start();
    LOG_INFO("MeshSat Iridium: BLE serial service up (%s)", requireEncryption ? "pairing required" : "open");
}

void IridiumPipe::openUart()
{
    modemUart.setRxBufferSize(UART_RX_BUFFER_BYTES);
    modemUart.setTxBufferSize(UART_TX_BUFFER_BYTES);
    modemUart.begin(MESHSAT_IRIDIUM_BAUD, SERIAL_8N1, MESHSAT_IRIDIUM_RX_PIN, MESHSAT_IRIDIUM_TX_PIN);
    modemUart.setHwFlowCtrlMode(UART_HW_FLOWCTRL_DISABLE);
    // Keeps RX idle-high when no modem is connected, so a floating wire is not read as data.
    gpio_pullup_en(static_cast<gpio_num_t>(MESHSAT_IRIDIUM_RX_PIN));
    uartOpen = true;
#if MESHSAT_IRIDIUM_JSPR
    // A bare CR ends whatever the ROM's reset text left in the 9704's line parser (it answers 405
    // MALFORMED), so a client's first request is not glued to it.
    modemUart.write("\r");
#endif
    LOG_INFO("MeshSat Iridium: RockBLOCK on UART%d, TX GPIO%d, RX GPIO%d, %d 8N1", MESHSAT_IRIDIUM_UART_NUM,
             MESHSAT_IRIDIUM_TX_PIN, MESHSAT_IRIDIUM_RX_PIN, MESHSAT_IRIDIUM_BAUD);
}

void IridiumPipe::closeUart()
{
    if (uartOpen)
        modemUart.end();
    uartOpen = false;
    // An idle-high TX pin or a pull-up would feed current into an unpowered modem.
    pinMode(MESHSAT_IRIDIUM_TX_PIN, INPUT);
    gpio_pullup_dis(static_cast<gpio_num_t>(MESHSAT_IRIDIUM_RX_PIN));
}

void IridiumPipe::powerModem(bool on)
{
#if defined(MESHSAT_IRIDIUM_ENABLE_PIN)
    // Ground Control's switch: I_EN high starts the 9704, I_EN low starts its shutdown; the cell stays on V_BATT.
    // The level and the direction are written first and take over the moment the hold is released, so the pad
    // never floats (floating, the 9704's own pull-up reads as high); then it is held again through any reset.
    // ESP-IDF calls, not Arduino's: the output register is written before the output is enabled, so a first
    // configuration after a power-on reset never pulses the pin low.
    const gpio_num_t pin = static_cast<gpio_num_t>(MESHSAT_IRIDIUM_ENABLE_PIN);
    gpio_set_level(pin, on ? 1 : 0);
    gpio_config_t conf = {};
    conf.pin_bit_mask = 1ULL << MESHSAT_IRIDIUM_ENABLE_PIN;
    conf.mode = GPIO_MODE_OUTPUT;
    conf.pull_up_en = GPIO_PULLUP_DISABLE;
    conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    conf.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&conf);
    gpio_hold_dis(pin);
    gpio_hold_en(pin);
    enableMemory.level = on ? 1 : 0;
    enableMemory.magic = ENABLE_MEMORY_MAGIC;
#if MESHSAT_IRIDIUM_JSPR
    // The guard and the minimum off interval count from the switch, not from boot.
    if (on)
        modemPoweredMs = millis();
    else
        modemOffMs = millis();
#endif
    LOG_INFO("MeshSat Iridium: I_EN %s (GPIO%d), the modem %s on the cell", on ? "high" : "low", MESHSAT_IRIDIUM_ENABLE_PIN,
             on ? "starts" : "shuts down");
#elif defined(MESHSAT_IRIDIUM_DCDC5_MV)
    if (!PMU) {
        LOG_WARN("MeshSat Iridium: no PMU, modem supply unchanged");
        return;
    }
    if (on) {
        // DCDC5 follows the battery once it drops below the set voltage; its under-voltage power-off must not shut the node down.
        if (PMU->getChipModel() == XPOWERS_AXP2101)
            static_cast<XPowersAXP2101 *>(PMU)->disableDC5LowVoltageTurnOff();
        PMU->setPowerChannelVoltage(XPOWERS_DCDC5, MESHSAT_IRIDIUM_DCDC5_MV);
        PMU->enablePowerOutput(XPOWERS_DCDC5);
    } else {
        PMU->disablePowerOutput(XPOWERS_DCDC5);
    }
#if MESHSAT_IRIDIUM_JSPR
    // The guard and the minimum off interval count from the switch, not from boot.
    if (on)
        modemPoweredMs = millis();
    else
        modemOffMs = millis();
#endif
    LOG_INFO("MeshSat Iridium: modem supply %s (DCDC5, %d mV, readback %s)", on ? "on" : "off", MESHSAT_IRIDIUM_DCDC5_MV,
             PMU->isPowerChannelEnable(XPOWERS_DCDC5) ? "on" : "off");
#else
    (void)on;
#endif
}

#if MESHSAT_IRIDIUM_JSPR
IridiumModemPower IridiumPipe::modemPower() const
{
    return modemPowerState;
}

#if defined(MESHSAT_PANEL_BUTTON_PIN) && defined(MESHSAT_IRIDIUM_ENABLE_PIN)
static constexpr const char *NVS_BUTTON_SEEN = "btnSeen";
static constexpr const char *NVS_BUTTON_KIND = "btnKind";
// The Hub contact the beacon writes to through the "@" lane: a contact of the unit's tenant with this name (spaces and
// case ignored) and an SMS number (MESHSAT-1667). Never a number here: this repository is public.
#ifndef MESHSAT_BEACON_CONTACT
#define MESHSAT_BEACON_CONTACT "beacon"
#endif
// A phone holding the modem gives it to a waiting beacon text once it has written nothing for this long; after the text
// has waited BEACON_PHONE_PATIENCE_MS, a short gap between the phone's requests is enough.
static constexpr uint32_t BEACON_PHONE_QUIET_MS = 3 * 1000UL;
static constexpr uint32_t BEACON_PHONE_PATIENCE_MS = 30 * 1000UL;
static constexpr uint32_t BEACON_PHONE_GAP_MS = 500;
static constexpr uint32_t FIX_SAMPLE_MS = 1000;

// Wakes the screen as a press on the unit's own button does (owner, 2 Nov 2026): on every flip of the panel switch,
// and with every beacon message. A flip also lifts a screen the owner switched off from the phone, as the unit's
// button does; a beacon message only wakes a screen that went dark on its timeout.
static void wakeScreen(bool liftForcedOff)
{
    if (liftForcedOff)
        meshsat::onUserButton();
    powerFSM.trigger(EVENT_PRESS);
}

bool IridiumPipe::beaconOn() const
{
    return beacon.on();
}

bool IridiumPipe::beaconDraining() const
{
    return beacon.isDraining();
}

uint32_t IridiumPipe::beaconNextInMs() const
{
    return beacon.nextInMs(millis());
}

void IridiumPipe::putBeaconStats(uint8_t *out, size_t &at) const
{
    // 52: 0 not in use (the switch never pressed on this node), 1 off, 2 on, 3 off and sending its last message.
    out[at++] = !arming.active() ? 0 : (beacon.on() ? 2 : (beacon.isDraining() ? 3 : 1));
    out[at++] = beaconLastOffCode;
    const uint32_t handed = iridiumImtModule ? iridiumImtModule->beaconHandedCount() : 0;
    const uint16_t handed16 = handed > 0xFFFF ? 0xFFFF : static_cast<uint16_t>(handed);
    out[at++] = static_cast<uint8_t>(handed16 & 0xFF);
    out[at++] = static_cast<uint8_t>(handed16 >> 8);
    for (int i = 0; i < 4; ++i)
        out[at++] = static_cast<uint8_t>((beaconOnUptimeS >> (8 * i)) & 0xFF);
    const uint16_t interval = static_cast<uint16_t>(meshsat::BeaconTimes().intervalMs / 1000);
    const uint16_t limit = static_cast<uint16_t>(meshsat::ArmingTimes().limitMs / 1000);
    out[at++] = static_cast<uint8_t>(interval & 0xFF);
    out[at++] = static_cast<uint8_t>(interval >> 8);
    out[at++] = static_cast<uint8_t>(limit & 0xFF);
    out[at++] = static_cast<uint8_t>(limit >> 8);
}

bool IridiumPipe::panelButtonActive() const
{
    return arming.active();
}

bool IridiumPipe::satelliteArmed() const
{
    return arming.armed();
}

void IridiumPipe::restoreArming(uint32_t now)
{
    pinMode(MESHSAT_PANEL_BUTTON_PIN, INPUT_PULLUP);
    bool seen = false;
    uint8_t kind = 0;
    Preferences prefs;
    if (prefs.begin("meshsat", true)) {
        seen = prefs.getBool(NVS_BUTTON_SEEN, false);
        kind = prefs.getUChar(NVS_BUTTON_KIND, 0);
        prefs.end();
    }
    const meshsat::SwitchKind switchKind = kind == 1 ? meshsat::SwitchKind::Latching : meshsat::SwitchKind::Unknown;
    const bool pressed = digitalRead(MESHSAT_PANEL_BUTTON_PIN) == LOW;
    arming.restore(now, seen, switchKind, pressed);
    if (!seen)
        LOG_INFO("MeshSat panel button: GPIO%d never pressed on this unit, no beacon until it is", MESHSAT_PANEL_BUTTON_PIN);
    else
        LOG_INFO("MeshSat panel button: GPIO%d, %s switch, %s; beacon off after the reset%s", MESHSAT_PANEL_BUTTON_PIN,
                 switchKind == meshsat::SwitchKind::Latching ? "latching" : "momentary", pressed ? "pressed" : "released",
                 pressed && switchKind == meshsat::SwitchKind::Latching ? ", release and press it for the beacon" : "");
}

bool IridiumPipe::cellAllowsArming() const
{
    // The arming threshold is the supply's on-threshold (R13: arming refused below about 3,75 V); USB always allows it.
    if (powerStatus && powerStatus->getHasUSB())
        return true;
    return powerStatus && powerStatus->getHasBattery() && powerStatus->getBatteryVoltageMv() >= MESHSAT_IRIDIUM_CELL_ON_MV;
}

void IridiumPipe::noteArmEvent(meshsat::ArmEvent ev, uint32_t now)
{
    if (ev == meshsat::ArmEvent::None)
        return;
    stat.armEvent = static_cast<uint8_t>(ev);
    stat.armEventMs = now == 0 ? 1 : now;
    switch (ev) {
    case meshsat::ArmEvent::Armed:
        LOG_INFO("MeshSat panel button: beacon on: position now and every 10 min to \"@%s\"; off after 15 min without "
                 "satellite traffic, 30 min at most",
                 MESHSAT_BEACON_CONTACT);
        beaconHandedAtArm = iridiumImtModule ? iridiumImtModule->beaconHandedCount() : 0;
        beacon.onArmed(now);
        beaconOnUptimeS = now / 1000;
        break;
    case meshsat::ArmEvent::RefusedCellLow:
        LOG_WARN("MeshSat panel button: beacon not on, the cell is under %d mV", MESHSAT_IRIDIUM_CELL_ON_MV);
        break;
    case meshsat::ArmEvent::LatchingDetected:
        LOG_INFO("MeshSat panel button: held down 10 s, a latching switch: in = beacon on, out = beacon off from now on");
        break;
    case meshsat::ArmEvent::DisarmedByButton:
    case meshsat::ArmEvent::DisarmedIdle:
    case meshsat::ArmEvent::DisarmedLimit: {
        LOG_INFO("MeshSat panel button: %s", meshsat::armEventText(ev));
        const meshsat::BeaconOffReason why =
            ev == meshsat::ArmEvent::DisarmedIdle
                ? meshsat::BeaconOffReason::Idle
                : (ev == meshsat::ArmEvent::DisarmedLimit ? meshsat::BeaconOffReason::Limit : meshsat::BeaconOffReason::Switch);
        const bool handed = iridiumImtModule && iridiumImtModule->beaconHandedCount() != beaconHandedAtArm;
        if (!handed)
            beaconLastOffCode = 5;
        else
            beaconLastOffCode = why == meshsat::BeaconOffReason::Idle ? 2 : (why == meshsat::BeaconOffReason::Limit ? 3 : 1);
        if (beacon.onDisarmed(now, why, handed)) {
            if (iridiumImtModule)
                iridiumImtModule->dropBeaconTexts();
            LOG_INFO("MeshSat beacon: off before any message reached the modem, nothing sent");
        } else if (handed) {
            LOG_INFO("MeshSat beacon: off (%s); the node keeps the modem for the last message, %u s at most",
                     meshsat::beaconOffReasonText(why), static_cast<unsigned>(meshsat::BeaconTimes().drainMs / 1000));
        }
        break;
    }
    case meshsat::ArmEvent::DisarmedCellLow:
        LOG_INFO("MeshSat panel button: %s", meshsat::armEventText(ev));
        beaconLastOffCode = 4;
        beacon.onCellLow();
        if (iridiumImtModule)
            iridiumImtModule->dropBeaconTexts();
        LOG_WARN("MeshSat beacon: off, the cell is too low for the modem; nothing more sent");
        break;
    default:
        LOG_INFO("MeshSat panel button: %s", meshsat::armEventText(ev));
        break;
    }
}

void IridiumPipe::sampleFix(uint32_t now)
{
    if (lastFixSampleMs != 0 && now - lastFixSampleMs < FIX_SAMPLE_MS)
        return;
    lastFixSampleMs = now == 0 ? 1 : now;
    const int32_t lat = localPosition.latitude_i;
    const int32_t lon = localPosition.longitude_i;
    if (lat == 0 && lon == 0)
        return;
    // A new fix is a new position or a new report time; the same report seen again keeps its age.
    const uint32_t reportTime = localPosition.time;
    if (!fixHave || lat != fixLatitudeI || lon != fixLongitudeI || reportTime != fixReportTime) {
        fixHave = true;
        fixLatitudeI = lat;
        fixLongitudeI = lon;
        fixSeenMs = now;
        fixReportTime = reportTime;
    }
    fixManual = config.position.fixed_position || localPosition.location_source == meshtastic_Position_LocSource_LOC_MANUAL;
}

bool IridiumPipe::beaconSettled() const
{
    return (!iridiumImtModule || iridiumImtModule->beaconWaitingCount() == 0) && stat.moInModem == 0;
}

void IridiumPipe::runBeacon(uint32_t now)
{
    sampleFix(now);
    const meshsat::BeaconKind kind = beacon.due(now);
    if (kind != meshsat::BeaconKind::None) {
        meshsat::BeaconFix fix;
        fix.have = fixHave;
        fix.latitudeI = fixLatitudeI;
        fix.longitudeI = fixLongitudeI;
        fix.ageS = (now - fixSeenMs) / 1000;
        fix.manual = fixManual;
        char text[200];
        const int n = meshsat::formatBeaconText(text, sizeof(text), MESHSAT_BEACON_CONTACT, kind, beacon.lastOffReason(), fix);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(text) || !iridiumImtModule || !iridiumImtModule->queueNodeText(text, true))
            LOG_WARN("MeshSat beacon: message could not be queued");
        // Taken either way: a message that cannot be queued now is not retried in a tight loop.
        beacon.taken(now, kind);
        wakeScreen(false);
    }
    const bool settled = beaconSettled();
    if (beacon.finishDrain(now, settled))
        LOG_INFO("MeshSat beacon: %s", settled ? "the last message is out" : "the last message is not out yet and stays queued");
}

void IridiumPipe::runArming(uint32_t now)
{
    const bool pressed = digitalRead(MESHSAT_PANEL_BUTTON_PIN) == LOW;
    const meshsat::ArmEvent ev = arming.update(now, pressed, cellAllowsArming());
    uint32_t heldMs = 0;
    const meshsat::SatelliteArming::Edge edge = arming.takeEdge(&heldMs);
    if (edge == meshsat::SatelliteArming::Edge::Pressed)
        LOG_INFO("MeshSat panel button: pressed");
    else if (edge == meshsat::SatelliteArming::Edge::Released)
        LOG_INFO("MeshSat panel button: released after %u ms", static_cast<unsigned>(heldMs));
    if (edge != meshsat::SatelliteArming::Edge::None)
        wakeScreen(true);
    if (arming.takeDirty()) {
        Preferences prefs;
        if (prefs.begin("meshsat", false)) {
            prefs.putBool(NVS_BUTTON_SEEN, arming.active());
            prefs.putUChar(NVS_BUTTON_KIND, arming.kind() == meshsat::SwitchKind::Latching ? 1 : 0);
            prefs.end();
        }
    }
    noteArmEvent(ev, now);
}
#else
bool IridiumPipe::panelButtonActive() const
{
    return false;
}

bool IridiumPipe::satelliteArmed() const
{
    return false;
}

bool IridiumPipe::beaconOn() const
{
    return false;
}

bool IridiumPipe::beaconDraining() const
{
    return false;
}

uint32_t IridiumPipe::beaconNextInMs() const
{
    return 0;
}

void IridiumPipe::putBeaconStats(uint8_t *out, size_t &at) const
{
    // No panel switch in this build: beacon not in use, never on.
    for (int i = 0; i < 4; ++i)
        out[at++] = 0;
    for (int i = 0; i < 4; ++i)
        out[at++] = 0xFF;
    for (int i = 0; i < 4; ++i)
        out[at++] = 0;
}
#endif

// USB for the supply decision. XPowersLib's isVbusIn() is VBUS good AND not in VINDPM (the charger holding a sagging
// input voltage), which on a hub or a dock is false for most of the time with the cable in. On unit 0001 each of those,
// with the cell under the off-threshold, shut the 9704 down and started it again 30 s later (MESHSAT-1943). VBUS good
// alone is the cable; the power status reads the same since the fix in Power::readPowerStatus.
static bool usbPresent()
{
#ifdef HAS_PMU
    if (PMU && PMU->getChipModel() == XPOWERS_AXP2101)
        return static_cast<XPowersAXP2101 *>(PMU)->isVbusGood();
#endif
    return powerStatus && powerStatus->getHasUSB();
}

void IridiumPipe::sampleCell(uint32_t now)
{
    if (!Throttle::hasElapsed(lastCellSampleMs, CELL_SAMPLE_MS))
        return;
    lastCellSampleMs = now;
    // No reading yet counts as neither: the supply waits for the first one.
    const bool usb = usbPresent();
    const bool hasCell = powerStatus && powerStatus->getHasBattery();
    const int mv = hasCell ? powerStatus->getBatteryVoltageMv() : 0;
    // On USB the rail is fed from USB; the cell matters again the moment USB leaves.
    const bool ok = usb || (hasCell && mv >= MESHSAT_IRIDIUM_CELL_ON_MV);
    const bool low = !usb && hasCell && mv < MESHSAT_IRIDIUM_CELL_OFF_MV;
    cellOkSamples = ok ? (usb ? CELL_OK_SAMPLES : static_cast<uint8_t>(cellOkSamples < 255 ? cellOkSamples + 1 : 255)) : 0;
    cellLowSamples = low ? static_cast<uint8_t>(cellLowSamples < 255 ? cellLowSamples + 1 : 255) : 0;
}

void IridiumPipe::startModem(uint32_t now, bool railAlreadyOn)
{
    pinMode(MESHSAT_IRIDIUM_TX_PIN, INPUT);
    pinMode(MESHSAT_IRIDIUM_RX_PIN, INPUT);
    if (railAlreadyOn) {
        modemPoweredMs = now;
        LOG_INFO("MeshSat Iridium: modem already on at boot; it may be mid-start, guard restarted, nothing toggled");
    } else {
        powerModem(true);
        // The 9704 keeps no queue across its own restart (unit 0001, 24 Oct 2026): what was counted in it is gone.
        if (stat.moInModem > 0) {
            LOG_INFO("MeshSat Iridium: %u message(s) counted in the modem are gone with its restart", (unsigned)stat.moInModem);
            stat.moInModem = 0;
            queueMemory.magic = QUEUE_MEMORY_MAGIC;
            queueMemory.inModem = 0;
        }
    }
    modemPowerState = IridiumModemPower::Starting;
    stat.modemAnswered = false;
    probeAwaiting = false;
    probeMisses = 0;
    probeIntervalMs = PROBE_INTERVAL_MIN_MS;
    faultNoStart = false;
#ifdef MESHSAT_IRIDIUM_BOOTED_PIN
    stopAfterBoot = false;
#endif
}

void IridiumPipe::stopModem(const char *why)
{
    // The documented order: serial stops, the inputs go high-impedance, then the supply. The 9704
    // finishes its own shutdown on its supercapacitors.
    closeUart();
    powerModem(false);
    modemPowerState = IridiumModemPower::Inhibited;
    stat.modemAnswered = false;
    probeAwaiting = false;
    cellOkSamples = 0;
#ifdef MESHSAT_IRIDIUM_BOOTED_PIN
    stopAfterBoot = false;
#endif
#ifdef MESHSAT_IRIDIUM_ENABLE_PIN
    // I_EN stays low until I_BTD reads low: the modem finishes its shutdown on its supercapacitors.
    shutdownPending = true;
    shutdownCommandedMs = millis();
    lastShutdownWarnMs = shutdownCommandedMs;
#endif
    LOG_WARN("MeshSat Iridium: modem stop: %s", why);
    (void)why;
}

#ifdef MESHSAT_IRIDIUM_ENABLE_PIN
void IridiumPipe::resumeEnableAtBoot(uint32_t now)
{
    // The shutdown check (CE technical file, section 2): after a reset the modem's phase is not known from I_BTD
    // alone, since it is low while starting as well as when off. The level last commanded on I_EN is kept in RTC
    // memory and the pad was held through the reset; a power-on or brownout reset has neither, and then the
    // 9704's own pull-up has already started the modem. Nothing is toggled here: a start runs to I_BTD high and
    // a shutdown runs to I_BTD low, as Ground Control's cycle rule asks.
    const bool booted = digitalRead(MESHSAT_IRIDIUM_BOOTED_PIN) == HIGH;
    const bool remembered = enableMemory.magic == ENABLE_MEMORY_MAGIC;
    LOG_INFO("MeshSat Iridium: the cell feeds the modem on V_BATT; it is shut down under %d mV and started above %d mV",
             MESHSAT_IRIDIUM_CELL_OFF_MV, MESHSAT_IRIDIUM_CELL_ON_MV);
    if (remembered && enableMemory.level == 0) {
        powerModem(false);
        modemPowerState = IridiumModemPower::Inhibited;
        modemOffMs = now;
        shutdownPending = booted;
        shutdownCommandedMs = now;
        lastShutdownWarnMs = now;
        LOG_INFO("MeshSat Iridium: shutdown check at boot: I_EN was low before the reset and stays low; I_BTD %s",
                 booted ? "still high, waiting for the modem to finish shutting down" : "low, the modem is off");
        return;
    }
    powerModem(true);
    startModem(now, true);
    LOG_INFO("MeshSat Iridium: shutdown check at boot: %s; I_EN high, I_BTD %s",
             remembered ? "I_EN was high before the reset" : "power-on or brownout reset, the 9704 started on its own pull-up",
             booted ? "high, the modem has booted" : "low, the modem is starting");
}
#endif

void IridiumPipe::sendProbe(uint32_t now)
{
    if (!uartOpen)
        openUart();
    modemUart.write("GET apiVersion {}\r");
    probeAwaiting = true;
    probeSentMs = now;
    lastProbeMs = now;
    if (modemPowerState == IridiumModemPower::Fault)
        LOG_INFO("MeshSat Iridium: fault, asking the modem again");
    else
        LOG_INFO("MeshSat Iridium: readiness probe %u of %u", static_cast<unsigned>(probeMisses + 1),
                 static_cast<unsigned>(PROBE_MISSES_TO_FAULT));
}

void IridiumPipe::runModemPower(uint32_t now)
{
    sampleCell(now);
    const bool cellLow = cellLowSamples >= CELL_LOW_SAMPLES;
#if defined(MESHSAT_PANEL_BUTTON_PIN) && defined(MESHSAT_IRIDIUM_ENABLE_PIN)
    // A low cell turns the beacon off, so voltage recovery never turns it on again. The panel switch itself never
    // powers the modem down: it is the beacon's switch only, and the modem never stays off for it (owner, 6 Nov
    // 2026; until then a switch pulled out cut the 9704's supply and no phone could send through the node).
    if (cellLow && arming.armed())
        noteArmEvent(arming.disarmForCell(), now);
    if (cellLow && beacon.isDraining()) {
        beaconLastOffCode = 4;
        beacon.onCellLow();
        if (iridiumImtModule)
            iridiumImtModule->dropBeaconTexts();
        LOG_WARN("MeshSat beacon: the cell is too low for the modem; the last message is not sent");
    }
#endif
    const bool stopWanted = cellLow;
    const char *stopWhy = "cell under the off-threshold";
    const bool clientOn = currentOwner.load() != IridiumModemOwner::None;
    switch (modemPowerState) {
    case IridiumModemPower::Inhibited:
#ifdef MESHSAT_IRIDIUM_ENABLE_PIN
        if (shutdownPending) {
            if (digitalRead(MESHSAT_IRIDIUM_BOOTED_PIN) == LOW) {
                shutdownPending = false;
                // The minimum off interval counts from the confirmed shutdown.
                modemOffMs = now;
                LOG_INFO("MeshSat Iridium: I_BTD low, the modem has shut down (%u s after I_EN went low)",
                         static_cast<unsigned>((now - shutdownCommandedMs) / 1000));
            } else {
                if (Throttle::hasElapsed(lastShutdownWarnMs, SHUTDOWN_WARN_MS)) {
                    lastShutdownWarnMs = now;
                    LOG_WARN("MeshSat Iridium: I_BTD still high %u s after I_EN went low; I_EN stays low until it drops",
                             static_cast<unsigned>((now - shutdownCommandedMs) / 1000));
                }
                return;
            }
        }
#endif
        if (modemOffMs != 0 && !Throttle::hasElapsed(modemOffMs, MIN_OFF_MS))
            return;
        if (cellOkSamples >= CELL_OK_SAMPLES)
            startModem(now, false);
        return;
    case IridiumModemPower::Starting:
#ifdef MESHSAT_IRIDIUM_BOOTED_PIN
        if (stopWanted && !stopAfterBoot) {
#ifdef MESHSAT_IRIDIUM_ENABLE_PIN
            // Never flip I_EN before I_BTD has confirmed the start (Ground Control): the stop waits for it.
            stopAfterBoot = true;
            LOG_WARN("MeshSat Iridium: %s while the modem starts; I_EN stays high until I_BTD confirms the start, then "
                     "the modem is shut down",
                     stopWhy);
#else
            stopModem(stopWhy);
            return;
#endif
        }
        if (digitalRead(MESHSAT_IRIDIUM_BOOTED_PIN) == HIGH) {
            if (stopAfterBoot) {
                stopModem("stop asked for while starting; the start completed first");
                return;
            }
            openUart();
            modemPowerState = IridiumModemPower::Running;
            LOG_INFO("MeshSat Iridium: I_BTD high, the modem has booted");
        } else if (Throttle::hasElapsed(modemPoweredMs, BOOTED_WAIT_MAX_MS)) {
            if (stopAfterBoot) {
                // The start never completed, so the cycle rule has nothing to wait for; the stop wins.
                stopModem("stop asked for while starting and I_BTD never went high");
                return;
            }
            modemPowerState = IridiumModemPower::Fault;
            faultNoStart = true;
            LOG_ERROR("MeshSat Iridium: I_BTD never went high; supply left on, no power cycle, fault until I_BTD goes "
                      "high and the modem answers");
        }
#else
        if (stopWanted) {
            stopModem(stopWhy);
            return;
        }
        // Four wires: nothing says booted. After the guard, one probe into a modem whose start is unobserved.
        if (Throttle::hasElapsed(modemPoweredMs, JSPR_BOOT_WAIT_MS)) {
            modemPowerState = IridiumModemPower::Running;
            if (clientOn)
                openUart();
            else
                sendProbe(now);
        }
#endif
        return;
    case IridiumModemPower::Running:
        if (stopWanted) {
            stopModem(stopWhy);
            return;
        }
#ifdef MESHSAT_IRIDIUM_BOOTED_PIN
        if (digitalRead(MESHSAT_IRIDIUM_BOOTED_PIN) == LOW) {
            // The modem shut itself down (its supply went under the floor): wait for it, nothing toggled.
            closeUart();
            stat.modemAnswered = false;
            modemPoweredMs = now;
            modemPowerState = IridiumModemPower::Starting;
            LOG_WARN("MeshSat Iridium: I_BTD low, the modem shut down; waiting for it");
            return;
        }
#endif
        if (stat.modemAnswered) {
            probeAwaiting = false;
            probeMisses = 0;
            if (!uartOpen)
                openUart();
            return;
        }
        if (clientOn) {
            // The client's own traffic confirms the modem; the pipe sends nothing of its own.
            if (!uartOpen)
                openUart();
            return;
        }
        if (probeAwaiting) {
            if (!Throttle::hasElapsed(probeSentMs, PROBE_REPLY_MS))
                return;
            probeAwaiting = false;
            probeMisses++;
            closeUart();
            if (probeMisses >= PROBE_MISSES_TO_FAULT) {
                modemPowerState = IridiumModemPower::Fault;
                faultNoStart = false;
                LOG_ERROR("MeshSat Iridium: no answer to %u probes; supply left on, no power cycle, fault until the modem "
                          "answers, asked again every %u min",
                          static_cast<unsigned>(probeMisses), static_cast<unsigned>(FAULT_PROBE_INTERVAL_MS / 60000));
            } else {
                probeIntervalMs = probeIntervalMs * 2 > PROBE_INTERVAL_MAX_MS ? PROBE_INTERVAL_MAX_MS : probeIntervalMs * 2;
                LOG_WARN("MeshSat Iridium: no answer to probe %u of %u, next in %u s", static_cast<unsigned>(probeMisses),
                         static_cast<unsigned>(PROBE_MISSES_TO_FAULT), static_cast<unsigned>(probeIntervalMs / 1000));
            }
            return;
        }
        if (Throttle::hasElapsed(lastProbeMs, probeIntervalMs))
            sendProbe(now);
        return;
    case IridiumModemPower::Fault:
        if (stopWanted) {
            stopModem(stopWhy);
            return;
        }
        if (stat.modemAnswered) {
            modemPowerState = IridiumModemPower::Running;
            faultNoStart = false;
            probeAwaiting = false;
            probeMisses = 0;
            probeIntervalMs = PROBE_INTERVAL_MIN_MS;
            LOG_INFO("MeshSat Iridium: fault cleared, the modem answered");
            return;
        }
        // A client may try on its own; an answer clears the fault.
        if (clientOn) {
            probeAwaiting = false;
            if (!uartOpen)
                openUart();
            return;
        }
        // A fault is not the end (MESHSAT-1943: unit 0001 sat on one for days over a 9704 that was up and answered
        // at the first read after a reboot). Nothing is toggled; the modem is watched and asked again.
#ifdef MESHSAT_IRIDIUM_BOOTED_PIN
        if (digitalRead(MESHSAT_IRIDIUM_BOOTED_PIN) == LOW) {
            // Not started: nobody to ask.
            if (uartOpen)
                closeUart();
            probeAwaiting = false;
            if (!faultNoStart) {
                faultNoStart = true;
                LOG_WARN("MeshSat Iridium: fault, I_BTD low, the modem is not running; waiting for it");
            }
            return;
        }
        if (faultNoStart) {
            faultNoStart = false;
            LOG_INFO("MeshSat Iridium: fault, I_BTD went high after all");
            sendProbe(now);
            return;
        }
#endif
        if (probeAwaiting) {
            if (!Throttle::hasElapsed(probeSentMs, PROBE_REPLY_MS))
                return;
            probeAwaiting = false;
            closeUart();
            LOG_WARN("MeshSat Iridium: fault, still no answer, next question in %u min",
                     static_cast<unsigned>(FAULT_PROBE_INTERVAL_MS / 60000));
            return;
        }
        if (Throttle::hasElapsed(lastProbeMs, FAULT_PROBE_INTERVAL_MS))
            sendProbe(now);
        return;
    }
}

bool IridiumPipe::modemFaultNoStart() const
{
    return modemPowerState == IridiumModemPower::Fault && faultNoStart;
}
#else
IridiumModemPower IridiumPipe::modemPower() const
{
    return IridiumModemPower::Running;
}

bool IridiumPipe::modemFaultNoStart() const
{
    return false;
}

bool IridiumPipe::panelButtonActive() const
{
    return false;
}

bool IridiumPipe::satelliteArmed() const
{
    return false;
}

bool IridiumPipe::beaconOn() const
{
    return false;
}

bool IridiumPipe::beaconDraining() const
{
    return false;
}

uint32_t IridiumPipe::beaconNextInMs() const
{
    return 0;
}

void IridiumPipe::putBeaconStats(uint8_t *out, size_t &at) const
{
    // A 9603 build has no panel switch: beacon not in use, never on.
    for (int i = 0; i < 4; ++i)
        out[at++] = 0;
    for (int i = 0; i < 4; ++i)
        out[at++] = 0xFF;
    for (int i = 0; i < 4; ++i)
        out[at++] = 0;
}
#endif

int IridiumPipe::prepareDeepSleep(void *unused)
{
    (void)unused;
    meshsat::noteDeepSleep();
    closeUart();
    powerModem(false);
#ifdef MESHSAT_IRIDIUM_ENABLE_PIN
    // The held low on I_EN must survive deep sleep too, or the 9704's pull-up restarts the modem while the node sleeps.
    gpio_deep_sleep_hold_en();
#endif
    return 0;
}

bool IridiumPipe::tryAcquireForNode()
{
    IridiumModemOwner expected = IridiumModemOwner::None;
    if (!currentOwner.compare_exchange_strong(expected, IridiumModemOwner::Node))
        return false;
    // A health probe still out would be counted as a miss on release; the node's own traffic answers it.
    healthAwaiting = false;
    publishStatus();
    return true;
}

void IridiumPipe::releaseFromNode()
{
    IridiumModemOwner expected = IridiumModemOwner::Node;
    if (currentOwner.compare_exchange_strong(expected, IridiumModemOwner::None))
        publishStatus();
}

size_t IridiumPipe::nodeWrite(const uint8_t *data, size_t length)
{
    if (currentOwner.load() != IridiumModemOwner::Node || !data || length == 0)
        return 0;
    notePhoneBytes(data, length);
    return modemUart.write(data, length);
}

int IridiumPipe::nodeAvailable()
{
    if (currentOwner.load() != IridiumModemOwner::Node)
        return 0;
    return modemUart.available();
}

int IridiumPipe::nodeRead()
{
    if (currentOwner.load() != IridiumModemOwner::Node)
        return -1;
    const int value = modemUart.read();
    if (value >= 0)
        noteModemByte(static_cast<uint8_t>(value));
    return value;
}

void IridiumPipe::setOwner(IridiumModemOwner owner)
{
    currentOwner.store(owner);
    publishStatus();
}

// STATUS, contract v2: [version][owner][flags][csq]. Notified when the owner or the flags change;
// a new signal reading updates the value without a notification (STATS carries it).
void IridiumPipe::publishStatus()
{
    if (!statusCharacteristic)
        return;
    uint8_t status[STATUS_BYTES] = {CONTRACT_VERSION, static_cast<uint8_t>(currentOwner.load())};
    if (STATUS_BYTES >= 4) {
        status[2] = statusFlags();
        status[3] = stat.lastCsq >= 0 ? static_cast<uint8_t>(stat.lastCsq > 5 ? 5 : stat.lastCsq) : 0xFF;
    }
    const bool notify = status[1] != lastStatus[1] || (STATUS_BYTES >= 4 && status[2] != lastStatus[2]);
    statusCharacteristic->setValue(status, sizeof(status));
    if (notify)
        statusCharacteristic->notify();
    memcpy(lastStatus, status, sizeof(status));
}

uint8_t IridiumPipe::statusFlags() const
{
    uint8_t flags = 0;
    if (stat.sessionInFlight)
        flags |= 0x01;
    if (stat.ringPending)
        flags |= 0x02;
    // Bits 5 and 6 (MESHSAT-1671): the owner switched the status LED, the screen off.
    if (meshsat::ledForcedOff())
        flags |= 0x20;
    if (meshsat::screenForcedOff())
        flags |= 0x40;
    // Bit 7 (MESHSAT-1772): the satellite beacon is on.
    if (beaconOn())
        flags |= 0x80;
    if (stat.modemAnswered)
        flags |= 0x04;
    if (incoming && xStreamBufferBytesAvailable(incoming) > INCOMING_BYTES * 3 / 4)
        flags |= 0x08;
#if MESHSAT_IRIDIUM_JSPR
    // Bit 4: the modem speaks JSPR, a RockBLOCK 9704, so a client picks its driver without being told (8 Oct 2026).
    flags |= 0x10;
#endif
    return flags;
}

static void put16(uint8_t *out, size_t &at, uint16_t value)
{
    out[at++] = static_cast<uint8_t>(value & 0xFF);
    out[at++] = static_cast<uint8_t>(value >> 8);
}

static void put32(uint8_t *out, size_t &at, uint32_t value)
{
    for (int i = 0; i < 4; ++i)
        out[at++] = static_cast<uint8_t>((value >> (8 * i)) & 0xFF);
}

// STATS, contract v2: 64 bytes, little-endian, the layout in MESHSAT-1378 plus the beacon of MESHSAT-1772.
void IridiumPipe::publishStats()
{
    if (!statsCharacteristic || !Throttle::hasElapsed(lastStatsMs, STATS_NOTIFY_INTERVAL_MS))
        return;
    const uint32_t now = millis();
    uint8_t out[STATS_BYTES] = {0};
    size_t at = 0;
    out[at++] = STATS_VERSION;
    out[at++] = static_cast<uint8_t>(currentOwner.load());
    out[at++] = statusFlags();
    out[at++] = stat.lastCsq >= 0 ? static_cast<uint8_t>(stat.lastCsq > 5 ? 5 : stat.lastCsq) : 0xFF;
    put32(out, at, stat.lastCsq >= 0 ? (now - stat.lastCsqMs) / 1000 : 0xFFFFFFFFu);
    put32(out, at, stat.sessions);
    put16(out, at, static_cast<uint16_t>(static_cast<int16_t>(stat.lastMoStatus)));
    put16(out, at, static_cast<uint16_t>(stat.lastMomsn));
    put16(out, at, static_cast<uint16_t>(static_cast<int16_t>(stat.lastMtStatus)));
    put16(out, at, static_cast<uint16_t>(stat.lastMtQueued));
    put32(out, at, stat.lastSessionMs != 0 ? (now - stat.lastSessionMs) / 1000 : 0xFFFFFFFFu);
    put32(out, at, now / 1000);
    put32(out, at, BleWatchdog::rebootCount());
    put32(out, at, stat.phoneBytesDropped);
    uint32_t nodeSessions = 0, nodeSent = 0, nodeReceived = 0;
    uint8_t dayUsed = 0, dayCap = 0;
#if MESHSAT_IRIDIUM_JSPR
    // IMT has no sessions or daily cap: the attempts with a final status stand in for sessions.
    if (iridiumImtModule) {
        nodeSent = iridiumImtModule->sentAsNodeCount();
        nodeReceived = iridiumImtModule->receivedAsNodeCount();
        nodeSessions = nodeSent + iridiumImtModule->failedAsNodeCount();
    }
#else
    if (iridiumModule) {
        nodeSessions = iridiumModule->sessionsAsNodeCount();
        nodeSent = iridiumModule->sentAsNodeCount();
        nodeReceived = iridiumModule->receivedAsNodeCount();
        dayUsed = iridiumModule->daySessionsUsed();
        dayCap = iridiumModule->daySessionsCap();
    }
#endif
    put32(out, at, nodeSessions);
    put32(out, at, nodeSent);
    put32(out, at, nodeReceived);
    out[at++] = dayUsed;
    out[at++] = dayCap;
    // Why the previous run ended, and the battery at that stop in units of 100 mV (0 = not recorded).
    out[at++] = static_cast<uint8_t>(meshsat::lastDownCause());
    out[at++] = meshsat::lastDownBatteryDecivolts();
    // 52 to 63: the satellite beacon (MESHSAT-1772). Static while nothing changes, so it adds no notifications.
    putBeaconStats(out, at);

    // Ages move every second; compare everything but them so idle nodes stay quiet.
    uint8_t compareNew[STATS_BYTES];
    uint8_t compareOld[STATS_BYTES];
    memcpy(compareNew, out, STATS_BYTES);
    memcpy(compareOld, lastStats, STATS_BYTES);
    memset(compareNew + 4, 0, 4);
    memset(compareOld + 4, 0, 4);
    memset(compareNew + 20, 0, 4);
    memset(compareOld + 20, 0, 4);
    memset(compareNew + 24, 0, 4);
    memset(compareOld + 24, 0, 4);
    const bool changed = memcmp(compareNew, compareOld, STATS_BYTES) != 0;
    statsCharacteristic->setValue(out, STATS_BYTES);
    if (changed)
        statsCharacteristic->notify();
    memcpy(lastStats, out, STATS_BYTES);
    lastStatsMs = now;
}

// PASS, contract v2: [01][n][n x (u32 startEpochS, u16 durationS, u8 maxElevationDeg)], little-endian.
void IridiumPipe::noteSignal(int bars)
{
    stat.lastCsq = bars;
    stat.lastCsqMs = millis();
}

void IridiumPipe::onPassWrite(const uint8_t *data, size_t length)
{
    if (!data || length < 2 || data[0] != 1)
        return;
    size_t count = data[1];
    if (count > MAX_PASS_WINDOWS)
        count = MAX_PASS_WINDOWS;
    if (length < 2 + count * 7)
        return;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *p = data + 2 + i * 7;
        pendingPass[i].startEpochS = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                                     (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        pendingPass[i].durationS = static_cast<uint16_t>(p[4] | (p[5] << 8));
        pendingPass[i].maxElevationDeg = p[6];
    }
    pendingPassCount = count;
    pendingPassReady.store(true);
}

void IridiumPipe::onControlWrite(const uint8_t *data, size_t length)
{
    // Pairs of [switch][value]; anything else is ignored. Acted on in runOnce, not on the BLE thread
    // (the switches are written to flash).
    for (size_t i = 0; data && i + 1 < length; i += 2) {
        const uint8_t value = data[i + 1];
        if (value > 1)
            continue;
        if (data[i] == CONTROL_LED)
            pendingLed.store(value);
        else if (data[i] == CONTROL_SCREEN)
            pendingScreen.store(value);
    }
}

void IridiumPipe::applyPendingControl()
{
    const uint8_t led = pendingLed.exchange(0xFF);
    if (led != 0xFF)
        meshsat::setLedForcedOff(led == 1);
    const uint8_t screenWish = pendingScreen.exchange(0xFF);
    if (screenWish != 0xFF)
        meshsat::setScreenForcedOff(screenWish == 1);
}

void IridiumPipe::applyPendingPassList()
{
    if (!pendingPassReady.exchange(false))
        return;
    passCount = pendingPassCount;
    for (size_t i = 0; i < passCount; ++i)
        passWindows[i] = pendingPass[i];
    passListEverWritten = true;
    LOG_INFO("MeshSat Iridium: phone wrote %u pass window(s)", static_cast<unsigned>(passCount));
}

void IridiumPipe::onPhoneWrite(const uint8_t *data, size_t length)
{
    if (!incoming || !data || length == 0)
        return;
    lastPhoneWriteMs.store(millis());
    const size_t sent = xStreamBufferSend(incoming, data, length, 0);
    if (sent < length)
        phoneBytesDropped.fetch_add(static_cast<uint32_t>(length - sent));
}

void IridiumPipe::onPhoneSubscribe(uint16_t connHandle, bool subscribed)
{
    if (subscribed) {
        // While one link holds the modem, a CCCD write from another link changes nothing.
        if (phoneSubscribed.load() && phoneConnHandle.load() != connHandle) {
            foreignSubscribes++;
            return;
        }
        phoneConnHandle.store(connHandle);
        phoneSubscribed.store(true);
    } else if (phoneConnHandle.load() == connHandle) {
        phoneSubscribed.store(false);
        lastUnsubscribeMs.store(millis());
    }
}

void IridiumPipe::onLinkClosed(uint16_t connHandle)
{
    // Only the link that claimed the modem releases it. Before this, the claim was dropped only
    // when no link at all was left, so a phone killed without unsubscribing kept the modem for as
    // long as any other central stayed connected - and the BLE watchdog, which holds off while the
    // modem is owned, never fired (MESHSAT-1267, tested 20 Sep 2026).
    if (phoneSubscribed.load() && phoneConnHandle.load() == connHandle) {
        phoneSubscribed.store(false);
        lastUnsubscribeMs.store(millis());
    }
}

int32_t IridiumPipe::runOnce()
{
    updateOwner();
    reportDrops();
    applyPendingPassList();
    applyPendingControl();
    if (STATUS_BYTES >= 4 && statusFlags() != lastStatus[2])
        publishStatus();
    publishStats();

    // Bytes a phone writes without owning the modem are dropped, so nothing stale runs later.
    if (currentOwner.load() != IridiumModemOwner::Phone)
        discardPhoneBytes();

#if MESHSAT_IRIDIUM_JSPR
#if defined(MESHSAT_PANEL_BUTTON_PIN) && defined(MESHSAT_IRIDIUM_ENABLE_PIN)
    runArming(millis());
    runBeacon(millis());
#endif
    runModemPower(millis());
    if (!uartOpen) {
        // Supply off, start unconfirmed, or between probes: a client's bytes have nowhere to go.
        discardPhoneBytes();
        return IDLE_INTERVAL_MS;
    }
#endif

    bool busy = false;
    switch (currentOwner.load()) {
    case IridiumModemOwner::Phone:
        if (phoneSubscribed.load()) {
            busy |= pumpPhoneToModem();
            busy |= pumpModemToPhone();
        } else {
            // The phone is gone but its session is still in flight: read the result, forward nothing.
            busy |= drainModem();
        }
        break;
    case IridiumModemOwner::None:
        busy |= drainModem();
#if !MESHSAT_IRIDIUM_JSPR
        // The 9704 gets no AT probe and no power cycle: it must finish a shutdown before power returns.
        runHealthCheck();
#endif
        break;
    case IridiumModemOwner::Node:
        break;
    }
    return busy ? BUSY_INTERVAL_MS : IDLE_INTERVAL_MS;
}

void IridiumPipe::updateOwner()
{
    // NimBLE may not report an unsubscribe when the link drops, so a lost connection counts as one.
    if (phoneSubscribed.load() && (!bleServer || bleServer->getConnectedCount() == 0)) {
        phoneSubscribed.store(false);
        lastUnsubscribeMs.store(millis());
    }

    const IridiumModemOwner owner = currentOwner.load();
    if (phoneSubscribed.load()) {
#if MESHSAT_IRIDIUM_JSPR && defined(MESHSAT_PANEL_BUTTON_PIN) && defined(MESHSAT_IRIDIUM_ENABLE_PIN)
        // A beacon text waiting goes first (MESHSAT-1667): the phone keeps the modem until it has been quiet a few
        // seconds, then lends it to the node, which gives it back once the text is in the modem.
        if (iridiumImtModule && iridiumImtModule->beaconWaitingCount() > 0) {
            const uint32_t quietMs = Throttle::hasElapsed(iridiumImtModule->beaconWaitingSinceMs(), BEACON_PHONE_PATIENCE_MS)
                                         ? BEACON_PHONE_GAP_MS
                                         : BEACON_PHONE_QUIET_MS;
            if (owner == IridiumModemOwner::Phone && !stat.sessionInFlight && pendingLength == 0 &&
                (!incoming || xStreamBufferIsEmpty(incoming)) && Throttle::hasElapsed(lastPhoneWriteMs.load(), quietMs)) {
                setOwner(IridiumModemOwner::None);
                LOG_INFO("MeshSat Iridium: the phone lends the modem to the beacon");
            }
            return;
        }
#endif
        if (owner == IridiumModemOwner::None) {
            if (healthAwaiting) {
                // The probe's reply must not land in the phone's first command.
                healthAwaiting = false;
                flushing = true;
                flushStartMs = millis();
            }
            holdLogged = false;
            setOwner(IridiumModemOwner::Phone);
            LOG_INFO("MeshSat Iridium: phone owns the modem");
        }
        return;
    }

    if (owner != IridiumModemOwner::Phone)
        return;

    if (stat.sessionInFlight && !Throttle::hasElapsed(stat.sessionStartMs, SESSION_CAP_MS)) {
        if (!holdLogged) {
            LOG_INFO("MeshSat Iridium: phone gone with a session in flight, holding the modem for its result");
            holdLogged = true;
        }
        return;
    }
    // A resubscribe from the same phone within the window keeps the claim, so a flapping CCCD
    // does not release and re-acquire the modem.
    if (!Throttle::hasElapsed(lastUnsubscribeMs.load(), RELEASE_DEBOUNCE_MS))
        return;

    if (stat.sessionInFlight) {
        LOG_WARN("MeshSat Iridium: session gave no result within %us, releasing anyway", (unsigned)(SESSION_CAP_MS / 1000));
        stat.sessionInFlight = false;
        sessionInFlightFlag.store(false);
    }
    pendingLength = 0;
    if (incoming)
        xStreamBufferReset(incoming);
    setOwner(IridiumModemOwner::None);
    stat.lastPhoneReleaseMs = millis();
    LOG_INFO("MeshSat Iridium: phone released the modem");
}

void IridiumPipe::reportDrops()
{
    const uint32_t dropped = phoneBytesDropped.exchange(0);
    if (dropped > 0) {
        dropsSinceLog += dropped;
        stat.phoneBytesDropped += dropped;
    }
    if (dropsSinceLog > 0 && Throttle::hasElapsed(lastDropLogMs, DROP_LOG_INTERVAL_MS)) {
        LOG_WARN("MeshSat Iridium: %u bytes from the phone dropped, incoming buffer full (%u since boot)",
                 static_cast<unsigned>(dropsSinceLog), static_cast<unsigned>(stat.phoneBytesDropped));
        dropsSinceLog = 0;
        lastDropLogMs = millis();
    }
    const uint32_t foreign = foreignSubscribes.exchange(0);
    if (foreign > 0) {
        stat.foreignSubscribes += foreign;
        LOG_WARN("MeshSat Iridium: %u subscribe(s) from a link that does not own the modem, ignored",
                 static_cast<unsigned>(foreign));
    }
}

void IridiumPipe::discardPhoneBytes()
{
    if (!incoming)
        return;
    uint8_t scratch[COPY_CHUNK_BYTES];
    size_t discarded = 0;
    size_t count = 0;
    while ((count = xStreamBufferReceive(incoming, scratch, sizeof(scratch), 0)) > 0)
        discarded += count;
    if (discarded > 0)
        LOG_WARN("MeshSat Iridium: %u bytes written without owning the modem, discarded", static_cast<unsigned>(discarded));
}

bool IridiumPipe::pumpPhoneToModem()
{
    if (!incoming)
        return false;
    bool moved = false;
    uint8_t chunk[COPY_CHUNK_BYTES];
    while (true) {
        const int space = modemUart.availableForWrite();
        if (space <= 0)
            break;
        const size_t want = static_cast<size_t>(space) < sizeof(chunk) ? static_cast<size_t>(space) : sizeof(chunk);
        const size_t count = xStreamBufferReceive(incoming, chunk, want, 0);
        if (count == 0)
            break;
        notePhoneBytes(chunk, count);
        modemUart.write(chunk, count);
        moved = true;
    }
    return moved;
}

bool IridiumPipe::pumpModemToPhone()
{
    if (!txCharacteristic)
        return false;
    if (flushing) {
        if (!Throttle::hasElapsed(flushStartMs, FLUSH_MS))
            return drainModem();
        flushing = false;
    }
    bool moved = false;
    const size_t limit = notifyChunkLimit();
    for (int i = 0; i < MAX_NOTIFIES_PER_RUN; ++i) {
        if (pendingLength == 0) {
            while (pendingLength < limit && modemUart.available() > 0) {
                const int value = modemUart.read();
                if (value < 0)
                    break;
                noteModemByte(static_cast<uint8_t>(value));
                pendingChunk[pendingLength++] = static_cast<uint8_t>(value);
            }
            if (pendingLength == 0)
                break;
        }
        notifyFailed = false;
        txCharacteristic->setValue(pendingChunk, pendingLength);
        txCharacteristic->notify();
        if (notifyFailed)
            return true;
        pendingLength = 0;
        moved = true;
    }
    return moved;
}

bool IridiumPipe::drainModem()
{
    size_t count = 0;
    while (modemUart.available() > 0) {
        const int value = modemUart.read();
        if (value < 0)
            break;
        noteModemByte(static_cast<uint8_t>(value));
        ++count;
    }
    if (count == 0)
        return false;
    unownedBytes += static_cast<uint32_t>(count);
    LOG_DEBUG("MeshSat Iridium: %u modem bytes read with no phone attached (%u total)", static_cast<unsigned>(count),
              static_cast<unsigned>(unownedBytes));
    return true;
}

void IridiumPipe::runHealthCheck()
{
    const uint32_t now = millis();

    if (powerCycling) {
        if (!Throttle::hasElapsed(powerCycleOffMs, POWER_CYCLE_OFF_MS))
            return;
        powerCycling = false;
        openUart();
        powerModem(true);
        lastHealthMs = now;
        nextHealthDelayMs = HEALTH_FIRST_DELAY_MS;
        return;
    }

    if (healthAwaiting) {
        if (!Throttle::hasElapsed(healthSentMs, HEALTH_REPLY_MS))
            return;
        healthAwaiting = false;
        stat.healthMisses++;
        lastHealthMs = now;
        nextHealthDelayMs = HEALTH_REPLY_MS * 2;
        LOG_WARN("MeshSat Iridium: modem did not answer AT (%u of %u)", static_cast<unsigned>(stat.healthMisses),
                 static_cast<unsigned>(HEALTH_MISSES_TO_CYCLE));
        if (stat.healthMisses < HEALTH_MISSES_TO_CYCLE)
            return;
        stat.healthMisses = 0;
        stat.modemAnswered = false;
#ifdef MESHSAT_IRIDIUM_DCDC5_MV
        stat.healthPowerCycles++;
        LOG_ERROR("MeshSat Iridium: modem silent, power-cycling its supply (%u so far)",
                  static_cast<unsigned>(stat.healthPowerCycles));
        closeUart();
        powerModem(false);
        powerCycling = true;
        powerCycleOffMs = now;
#else
        LOG_ERROR("MeshSat Iridium: modem silent, and this board cannot switch its supply");
        nextHealthDelayMs = HEALTH_INTERVAL_MS;
#endif
        return;
    }

    if (!Throttle::hasElapsed(lastHealthMs, nextHealthDelayMs))
        return;
    // Free: no session is opened, so no credit.
    modemUart.write("AT\r");
    healthAwaiting = true;
    healthSentMs = now;
    lastHealthMs = now;
    nextHealthDelayMs = HEALTH_INTERVAL_MS;
}

void IridiumPipe::notePhoneBytes(const uint8_t *data, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        const uint8_t value = data[i];
        if (payloadSkip > 0) {
            payloadSkip--;
            continue;
        }
        if (value == '\r' || value == '\n') {
            if (commandLength > 0)
                onCommandLine();
            commandLength = 0;
            continue;
        }
        if (commandLength >= COMMAND_LINE_BYTES - 1) {
            // Longer than any command the readers care about.
            commandLength = 0;
            continue;
        }
        commandLine[commandLength++] = static_cast<char>(toupper(value));
    }
}

void IridiumPipe::noteModemByte(uint8_t value)
{
    if (value == '\r' || value == '\n') {
        if (responseLength > 0)
            onResponseLine();
        responseLength = 0;
        return;
    }
    if (responseLength >= RESPONSE_LINE_BYTES - 1) {
#if MESHSAT_IRIDIUM_JSPR
        // JSON runs past the buffer; the code and target at the front are all the reader needs.
        return;
#else
        // Binary payload (SBDRB), not a response line.
        responseLength = 0;
        return;
#endif
    }
    responseLine[responseLength++] = static_cast<char>(value);
}

void IridiumPipe::onCommandLine()
{
    commandLine[commandLength] = '\0';
#if MESHSAT_IRIDIUM_JSPR
    // An AT session would be counted with no +SBDIX ever coming back to end it.
    return;
#endif
    // The payload and its two checksum bytes follow with no terminator; left in the line, they
    // would hide the next command, and a session right after a write would go unnoticed.
    if (strncmp(commandLine, "AT+SBDWB=", 9) == 0) {
        const long announced = strtol(commandLine + 9, nullptr, 10);
        payloadSkip = announced > 0 && announced <= MO_PAYLOAD_MAX_BYTES ? static_cast<size_t>(announced) + 2 : 0;
        return;
    }
    // AT+SBDIX and AT+SBDIXA both open a billed session.
    if (strncmp(commandLine, "AT+SBDIX", 8) == 0) {
        const uint32_t now = millis();
        stat.sessions++;
        stat.sessionInFlight = true;
        stat.sessionStartMs = now;
        sessionInFlightFlag.store(true);
        LOG_INFO("MeshSat Iridium: session %u started (%s)", static_cast<unsigned>(stat.sessions),
                 currentOwner.load() == IridiumModemOwner::Phone ? "phone" : "node");
    }
}

void IridiumPipe::onResponseLine()
{
    responseLine[responseLength] = '\0';
    const uint32_t now = millis();

#if MESHSAT_IRIDIUM_JSPR
    // "<code> <target> {json}": any reply, or an unsolicited 299, shows the 9704 is up.
    const unsigned char *code = reinterpret_cast<const unsigned char *>(responseLine);
    if (responseLength >= 4 && isdigit(code[0]) && isdigit(code[1]) && isdigit(code[2]) && code[3] == ' ') {
        if (!stat.modemAnswered)
            LOG_INFO("MeshSat Iridium: 9704 answers: %.48s", responseLine);
        LOG_DEBUG("MeshSat Iridium: JSPR %.48s", responseLine);
        stat.modemAnswered = true;
        stat.lastModemOkMs = now;
        // The modem's queue, counted as it passes whoever holds the modem: a message is in once the modem
        // answers its messageOriginate with an id, and out at its final status event.
        const int status = (code[0] - '0') * 100 + (code[1] - '0') * 10 + (code[2] - '0');
        const char *target = responseLine + 4;
#if defined(MESHSAT_PANEL_BUTTON_PIN) && defined(MESHSAT_IRIDIUM_ENABLE_PIN)
        // Satellite traffic for the 15-minute idle timeout: a message going in, its status, or one coming down.
        if (strncmp(target, "messageOriginate", 16) == 0 || strncmp(target, "messageTerminate", 16) == 0)
            arming.noteTraffic(now);
#endif
        if (status == 200 && strncmp(target, "messageOriginate ", 17) == 0 && strstr(target, "\"message_id\"") != nullptr) {
            if (stat.moInModem < 99)
                stat.moInModem++;
            queueMemory.magic = QUEUE_MEMORY_MAGIC;
            queueMemory.inModem = stat.moInModem;
            LOG_INFO("MeshSat Iridium: a message went into the modem, %u waiting for sky", (unsigned)stat.moInModem);
        } else if (status == 299 && strncmp(target, "messageOriginateStatus ", 23) == 0) {
            if (stat.moInModem > 0)
                stat.moInModem--;
            queueMemory.magic = QUEUE_MEMORY_MAGIC;
            queueMemory.inModem = stat.moInModem;
            LOG_INFO("MeshSat Iridium: the modem settled a message, %u waiting for sky", (unsigned)stat.moInModem);
        }
    }
    return;
#endif

    // Anything but READY (or the command's echo) while a payload is expected means the modem is not taking one.
    if (payloadSkip > 0 && strcmp(responseLine, "READY") != 0 && strncasecmp(responseLine, "AT", 2) != 0)
        payloadSkip = 0;

    if (strncmp(responseLine, "+SBDIX:", 7) == 0) {
        // +SBDIX: <MO status>, <MOMSN>, <MT status>, <MTMSN>, <MT length>, <MT queued>
        long fields[6] = {-1, 0, -1, 0, 0, 0};
        const char *cursor = responseLine + 7;
        for (int i = 0; i < 6; ++i) {
            char *end = nullptr;
            fields[i] = strtol(cursor, &end, 10);
            if (end == cursor)
                break;
            cursor = end;
            while (*cursor == ',' || *cursor == ' ')
                ++cursor;
        }
        stat.lastMoStatus = static_cast<int>(fields[0]);
        stat.lastMomsn = static_cast<uint32_t>(fields[1]);
        stat.lastMtStatus = static_cast<int>(fields[2]);
        stat.lastMtLength = static_cast<uint32_t>(fields[4]);
        stat.lastMtQueued = static_cast<uint32_t>(fields[5]);
        stat.lastSessionMs = now;
        stat.sessionInFlight = false;
        // A session that reached the gateway settles whether a message is still waiting; 32 never did.
        if (stat.lastMoStatus != 32) {
            const bool stillWaiting = stat.lastMtQueued > 0;
            if (stillWaiting && !stat.ringPending)
                stat.ringMs = now;
            stat.ringPending = stillWaiting;
        }
        sessionInFlightFlag.store(false);
        stat.modemAnswered = true;
        stat.lastModemOkMs = now;
        LOG_INFO("MeshSat Iridium: session result MO %d MOMSN %u MT %d length %u queued %u", stat.lastMoStatus,
                 static_cast<unsigned>(stat.lastMomsn), stat.lastMtStatus, static_cast<unsigned>(stat.lastMtLength),
                 static_cast<unsigned>(stat.lastMtQueued));
        return;
    }

    // +CSQ: (a fresh scan) and +CSQF: (the last known value) both carry 0-5.
    if (strncmp(responseLine, "+CSQ", 4) == 0) {
        const char *colon = strchr(responseLine, ':');
        stat.lastCsq = colon ? static_cast<int>(strtol(colon + 1, nullptr, 10)) : -1;
        stat.lastCsqMs = now;
        stat.modemAnswered = true;
        stat.lastModemOkMs = now;
        return;
    }

    if (strstr(responseLine, "SBDRING") != nullptr) {
        stat.ringPending = true;
        stat.ringMs = now;
        LOG_INFO("MeshSat Iridium: ring alert, a message is waiting");
        return;
    }

    // +SBDSX: <MO flag>, <MOMSN>, <MT flag>, <MTMSN>, <RA flag>, <msg waiting>: the free way to learn
    // that the gateway holds a message.
    if (strncmp(responseLine, "+SBDSX:", 7) == 0) {
        long fields[6] = {0, 0, 0, 0, 0, 0};
        const char *cursor = responseLine + 7;
        for (int i = 0; i < 6; ++i) {
            char *end = nullptr;
            fields[i] = strtol(cursor, &end, 10);
            if (end == cursor)
                break;
            cursor = end;
            while (*cursor == ',' || *cursor == ' ')
                ++cursor;
        }
        // The MT flag is a message already in the modem, read for free; it is no reason for a session.
        if ((fields[4] == 1 || fields[5] > 0) && !stat.ringPending) {
            stat.ringPending = true;
            stat.ringMs = now;
        }
        stat.modemAnswered = true;
        stat.lastModemOkMs = now;
        return;
    }

    if (strcmp(responseLine, "OK") == 0) {
        if (!stat.modemAnswered)
            LOG_INFO("MeshSat Iridium: modem answers");
        stat.modemAnswered = true;
        stat.lastModemOkMs = now;
        if (healthAwaiting) {
            healthAwaiting = false;
            stat.healthMisses = 0;
        }
        return;
    }

    if (strcmp(responseLine, "ERROR") == 0 && stat.sessionInFlight) {
        stat.sessionInFlight = false;
        sessionInFlightFlag.store(false);
        stat.lastSessionMs = now;
        LOG_WARN("MeshSat Iridium: session %u ended with ERROR", static_cast<unsigned>(stat.sessions));
    }
}

size_t IridiumPipe::notifyChunkLimit() const
{
    if (!bleServer)
        return DEFAULT_NOTIFY_BYTES;
    const uint16_t mtu = bleServer->getPeerMTU(phoneConnHandle.load());
    size_t limit = mtu > ATT_HEADER_BYTES + DEFAULT_NOTIFY_BYTES ? mtu - ATT_HEADER_BYTES : DEFAULT_NOTIFY_BYTES;
    return limit > MAX_NOTIFY_BYTES ? MAX_NOTIFY_BYTES : limit;
}

#endif
