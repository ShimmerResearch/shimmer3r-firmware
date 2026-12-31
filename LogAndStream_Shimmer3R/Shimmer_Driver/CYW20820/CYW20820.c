/*
 * CYW20820.c
 *
 *  Created on: Oct 23, 2023
 *      Author: MarkNolan
 */

#include "stdio.h"
#include "stm32u5xx.h"
#include "string.h"
#include "time.h"
#include <CYW20820/CYW20820.h>
#include <CYW20820/EZ-Serial/ezsapi.h>
#include <CYW20820/hal_CYW20820.h>
#include <stdlib.h>

#include "main.h"
#include "rtc.h"
#include "usart.h"

#include "log_and_stream_includes.h"

/* convenience functions for pretty-printing binary data as zero-padded hexadecimal */
#define printHex8(VARIABLE)            printHex((uint8_t *) &VARIABLE, 1, 1, 0)
#define printHex16(VARIABLE)           printHex((uint8_t *) &VARIABLE, 2, 1, 0)
#define printHex32(VARIABLE)           printHex((uint8_t *) &VARIABLE, 4, 1, 0)
#define printHexMac(VARIABLE)          printHex((uint8_t *) &VARIABLE, 6, 1, ':')

/* 1 prints every boot-sequence RX packet plus evt_p_cyspp_status - the trace
 * that shows whether CYSPP data mode engages on each BLE connection. Bench
 * diagnosis only; ships as 0. */
#define ENABLE_BT_INIT_RX_DEBUG_PRINTS 0

/*
 * Index: {1,2,3,4,5,6,7,8}
 * BR:    {-2,0,2,4,6,8,10,12},
 * EDR:   {-2,0,2,4,6,8,10,12},
 * BLE:   {-2,0,2,4,6,8,10,10}, */
#define BT_TX_POWER                    8

//#define CONNECTION_TIMEOUT_MS          10000 //10 seconds timeout
#define CONNECTION_TIMEOUT_S           10 //10 seconds timeout

/* Advertising names are composed at BT init from the EEPROM brand record
 * (stock default prefix "Shimmer3R") + "-XXXX" MAC ID suffix + interface
 * suffix, e.g. "Shimmer3R-1234-BT" / "Shimmer3R-1234-BLE". Buffers hold the
 * EZ-Serial uint8a_t format (leading length byte, no NUL) but are also kept
 * NUL-terminated so that &buf[1] can be used as a strstr() needle. */
#define ADV_NAME_SUFFIX_BT             "-BT"
#define ADV_NAME_SUFFIX_BLE            "-BLE"
static char advNameBt[1 + EEPROM_BRAND_BT_CLASSIC_MAX_CHARS + 5 + sizeof(ADV_NAME_SUFFIX_BT)];

static char advNameBle[1 + EEPROM_BRAND_BLE_MAX_CHARS + 5 + sizeof(ADV_NAME_SUFFIX_BLE)];

/* The BLE advertisement's Flags AD value. EZ-Serial's auto-generated
 * advertisement uses 0x06 (LE General Discoverable | "BR/EDR Not Supported"),
 * which tells every scanner this device has no classic Bluetooth side. Android
 * takes that at its word: it bonds a dual-mode sensor over LE only, never runs
 * classic SDP, never caches the SPP record - and Chrome's Bluetooth-serial
 * picker, which enumerates from cached SDP records, can then never list the
 * sensor. Clearing the "BR/EDR Not Supported" bit (0x04) is the standard way a
 * dual-mode device declares its classic side; bits 3/4 ("Simultaneous LE and
 * BR/EDR Capable") are deprecated since core spec 5.3 and stay 0. If a handset
 * turns out to want the legacy declaration, 0x1A is the pre-5.3 idiom. */
#define BLE_ADV_FLAGS_VALUE 0x02

/* CYSPP service UUID 65333333-a115-11e2-9e9a-0800200ca100, little-endian as it
 * appears on air. Captured from the module's own auto-generated advertisement
 * so the user-defined payload below replicates it byte for byte. */
static const uint8_t CYSPP_SERVICE_UUID_LE[16] = { 0x00, 0xA1, 0x0C, 0x20, 0x00,
  0x08, 0x9A, 0x9E, 0xE2, 0x11, 0x15, 0xA1, 0x33, 0x33, 0x33, 0x65 };

/* User-defined advertisement + scan-response payloads (uint8a: byte 0 is the
 * payload length). Content replicates the module's auto-generated packets
 * exactly - flags, CYSPP service UUID list, Cypress manufacturer data with the
 * zeroed CYSPP connection key, and the name in the scan response - changing
 * ONLY the flags value, so the one variable under test is the BR/EDR bit. */
static uint8_t bleAdvData[1 + 31];
static uint8_t bleSrData[1 + 31];

/* Fills bleAdvData/bleSrData. Called after buildAdvName() so the scan response
 * carries the current (possibly re-branded) BLE advertising name. */
static void buildBleAdvPayloads(void)
{
  uint8_t i = 1; /* [0] is the uint8a length prefix */
  uint8_t nameLen = (uint8_t) advNameBle[0];

  /* Flags */
  bleAdvData[i++] = 0x02;
  bleAdvData[i++] = 0x01;
  bleAdvData[i++] = BLE_ADV_FLAGS_VALUE;
  /* Complete list of 128-bit service class UUIDs: CYSPP */
  bleAdvData[i++] = 1 + sizeof(CYSPP_SERVICE_UUID_LE);
  bleAdvData[i++] = 0x07;
  memcpy(&bleAdvData[i], CYSPP_SERVICE_UUID_LE, sizeof(CYSPP_SERVICE_UUID_LE));
  i += sizeof(CYSPP_SERVICE_UUID_LE);
  /* Manufacturer specific data: Cypress (0x0131) + 4-byte CYSPP connection key
   * (0 = unset, matching the factory-default advertisement) */
  bleAdvData[i++] = 0x07;
  bleAdvData[i++] = 0xFF;
  bleAdvData[i++] = 0x31;
  bleAdvData[i++] = 0x01;
  memset(&bleAdvData[i], 0, 4);
  i += 4;
  bleAdvData[0] = i - 1;

  /* Scan response: complete local name. 29 bytes of name is the most that fits
   * a 31-byte payload; a longer brand name is truncated here only - the full
   * name is still set via gap_set_device_name. */
  if (nameLen > 29)
  {
    nameLen = 29;
  }
  bleSrData[1] = nameLen + 1;
  bleSrData[2] = 0x09;
  memcpy(&bleSrData[3], &advNameBle[1], nameLen);
  bleSrData[0] = nameLen + 2;
}

//Legacy pin code for RN42, RN4678 compatibility
static char pin_code[] = { 4, '1', '2', '3', '4' };

uint16_t expectedResponseIdx;
uint8_t active_conn_handle = 0xFF; //no active connection

ezs_packet_payload_t *rxPayloadPtr;

/* Response structures to hold data from EZ-Serial responses. Some responses need
 * to be kept for reference as the packets stored in rxPayloadPtr are overwritten with each get request t the BT module. */
ezs_rsp_system_query_firmware_version_t rsp_system_query_firmware_version;
ezs_rsp_system_get_bluetooth_address_t rsp_system_get_bluetooth_address;
ezs_rsp_gap_get_device_name_t rsp_gap_get_device_name_bt;
ezs_rsp_gap_get_device_name_t rsp_gap_get_device_name_ble;
ezs_rsp_system_get_tx_power_t rsp_system_get_tx_power;
ezs_rsp_bt_get_parameters_t rsp_bt_get_parameters;

static ezs_rsp_system_get_uart_parameters_t rsp_system_get_uart_parameters_ref
    = { .result = 0,
        .baud = BAUD_TO_USE,
        .autobaud = 0,
        .autocorrect = 0,
        .flow = FLOW_CONTROL,
        .databits = 8,
        .parity = 0,
        .stopbits = 1 };

/* BLE connection interval the module requests after connecting, in 1.25 ms
 * units. 6 = 7.5 ms, the minimum, and the bench says leave it there: BLE
 * throughput turned out to be capped by the host's per-connection-event byte
 * budget (~500 B/event on Windows - which also ignores this request and
 * renegotiates 15 ms for itself - and less on Android), so a longer interval
 * divides the same per-event budget over more time. Kept as a define because
 * it is the one link parameter this side can request: sweep 6/12/24/48 if a
 * future host behaves differently. Supervision timeout is 100 (units of
 * 10 ms = 1 s), which covers all of these. */
#define BLE_CONN_INTERVAL_1P25MS 6

static ezs_rsp_gap_get_conn_parameters_t rsp_gap_get_conn_parameters_ref = { .result = 0,
  .interval = BLE_CONN_INTERVAL_1P25MS,
  .slave_latency = 0,
  .supervision_timeout = 100,
  .scan_interval = 256,
  .scan_window = 256,
  .scan_timeout = 0 };

static ezs_rsp_gap_get_adv_parameters_t rsp_gap_get_adv_parameters_ref = {
  .result = 0,         //(Default=)
  .mode = 2,           //(Default=)
  .type = 3,           //(Default=)
  .channels = 7,       //(Default=)
  .high_interval = 50, //(Default=48), units of 0.625 ms. 50 = 31.24ms
  .high_duration = 0,  //(Default=30), 0 = infinite advertising
  .low_interval = 50,  //(Default=2048), units of 0.625 ms. 50 = 31.24ms
  .low_duration = 0,   //(Default=60), 0 = infinite advertising
  /* Bit 1 (0x02) = use the user-defined advertisement and scan-response data
   * loaded in the SET_BLE_ADV_DATA / SET_BLE_SR_DATA boot steps. Bit 0 (auto
   * advertise on boot/disconnect) stays clear - this firmware starts and stops
   * advertising explicitly. (Factory default = 0.) */
  .flags = 0x02,
  .direct_addr = { { 0 } }, //(Default=)
  .direct_address_type = 0  //(Default=)
};

static ezs_rsp_smp_get_privacy_mode_t rsp_smp_get_privacy_mode_ref = {
  .mode = 4,       //(Default=4)
  .interval = 300, //A value of 300 was read from eval kit. Datasheet states setting isn't supported.
};
/* Mode = 0x41
 * - 0x4X = BT Classic -> MITM Protection Not Required - Single Profiles/general
 *   bonding. Numeric comparison with automatic accept allowed.
 * - 0xX1 = BLE -> Required - General Bond
 *
 * Note: the LE Secure Connections nibble (0x08, i.e. mode 0x49) was
 * bench-tested and is inert with this module - every LE bond still paired
 * legacy (SecureConn:F on the host). Do not re-try it as a fix; see DEV-970. */
static ezs_rsp_smp_get_security_parameters_t rsp_smp_get_security_parameters_ref
    = { .mode = 0x41,
        .bonding = 1,
        .flags = 0x01,
        .keysize = 16,
        .io = 3, //3 = No Input + No Output – no ability to display or input anything (factory default)
        .pairprop = 0 }; //Default values
/* Mode = 0x40
 * - 0x4X = BT Classic -> MITM Protection Not Required - Single Profiles/general
 *   bonding. Numeric comparison with automatic accept allowed.
 * - 0xX0 = BLE -> Not required - No Bond
 */
static ezs_rsp_smp_get_security_parameters_t rsp_smp_get_security_parameters_ref_sd_sync
    = { .mode = 0x40,
        .bonding = 0,
        .flags = 0x04, //0x04 = Enable use of legacy PIN code during paring for BT classic device.
        .keysize = 16,
        .io = 3, //3 = No Input + No Output – no ability to display or input anything (factory default)
        .pairprop = 0 };

#if USE_GET_SET_SYSTEM_SLEEP_PARAM
static ezs_rsp_system_get_sleep_parameters_t rsp_system_get_sleep_parameters_ref = {
  .level = 1, //Factory default; see USE_GET_SET_SYSTEM_SLEEP_PARAM in CYW20820.h
#if ENABLE_FIX_08
  .hid_off_sleep_time = 0 //Default=0
#endif
};
#endif

/* Consecutive rejected SPP_SENDs, for rate-limiting the rejection print. */
static uint16_t sppSendFailStreak = 0;

/* Classic-SPP data path, decided per boot from the module firmware version.
 * Transparent until proven otherwise: an unparseable banner leaves a v1.4.17.x
 * module slow but functional, whereas the reverse would send SPP_SEND commands
 * a module below v1.4.17 does not understand and mute it. */
/* volatile: set from the boot sequence (main context) and read from the UART
 * RX/TX interrupt paths. */
static volatile uint8_t btTransparentMode = 1;

/* 1 between EVT_GAP_CONNECTED and EVT_GAP_DISCONNECTED, i.e. while the active
 * transport is BLE. Distinguishes "the raw CYSPP pipe is paused, hold the
 * data" from "this is a classic link, use SPP_SEND framing" - the two cases
 * look identical from the CYSPP data-mode state alone. */
/* volatile: set from the EZ-Serial event handler (interrupt context) and read
 * from BtTransmit() and the pin EXTI handlers. */
static volatile uint8_t btBleSessionActive = 0;

uint8_t BT_isTransparentMode(void)
{
  return btTransparentMode;
}

uint8_t BT_isBleSessionActive(void)
{
  return btBleSessionActive;
}

/* The module restarted while this MCU was running and had finished setting it
 * up (DEV-1164). The usual cause is a host updating the module over BLE OTA:
 * after a good VERIFY the module resets onto the new image by itself. Nothing
 * else tells the MCU - on the SPP_SEND path (v1.4.17+) a disconnect is only
 * ever learnt from the module's in-band disconnected event, which a module
 * that resets never sends, and the module may come back running a different
 * version (which decides the data path) on different UART settings (which
 * nothing re-applies). Rebooting the MCU re-reads the version and
 * re-provisions the module, so the sensor recovers on its own.
 *
 * Three signs reach here: the binary boot event, the ASCII boot banner (both
 * when the module comes back on the same baud), and a UART framing error (when
 * it comes back on another - see btUartErrorCallback()).
 *
 * The reboot is DELAYED, never immediate. The first sign can come while the
 * module is still switching images - its TX line glitches as it resets, which
 * reads as a framing error - and the MCU's start-up powers the module off and
 * on, which interrupts the switch and leaves it on the OLD image (bench, 15BC,
 * SWO-logged, 2026-10-11: rebooted at once, the module's next banner still
 * showed the old version). Each sign re-arms an RTC alarm, so the MCU reboots
 * BT_MODULE_RESTART_SETTLE_S after the last one.
 *
 * The signs arrive in the BT UART interrupt, which must not touch the RTC: the
 * RTC HAL lock can be held by task-context code that this interrupt preempts,
 * and HAL_RTC_SetAlarm_IT() would then fail with HAL_BUSY, leaving the alarm
 * unprogrammed. So the interrupt only records the sign and wakes the main
 * loop; BT_serviceModuleRestart(), called from the main loop, arms the alarm
 * in task context like every other RTC write.
 *
 * A deliberate stop or start of the module supersedes a pending recovery:
 * btInit() and btDeinit() bump btModuleEpoch, and an alarm armed under an
 * older epoch does nothing when it fires. (Cancelling the alarm there instead
 * would mean touching the RTC from btDeinit(), which SD sync reached from the
 * RTC alarm-B interrupt until DEV-1466 moved its schedule to
 * TASK_SD_SYNC_TICK.)
 *
 * Boots the MCU causes itself are not unexpected: power-up, the init
 * sequence's own resets and baud retries, BT switched back on for SD sync, and
 * the factory-reset sequence all run with btInitCmdsRunning or
 * btFactoryResetCmdsRunning set, and their banner is consumed by the
 * waitingForBtBoot capture rather than reaching this. Called from interrupt
 * context (BT UART receive / error). */
#define BT_MODULE_RESTART_SETTLE_S 10U

/* Set while the MCU itself is taking the module down. btDeinit() cuts the
 * module's power before it de-initialises the UART, and the RX line falling in
 * between reads as a framing error - which must not be taken for a module that
 * restarted on its own. Cleared when the module is next started, from which
 * point btInitCmdsRunning covers the start-up. */
static volatile uint8_t btModuleStopping = 0;

/* Bumped on every deliberate start and stop of the module. */
static volatile uint32_t btModuleEpoch = 0;

/* DEV-1824: BLE advertising starts BT_ADV_START_DELAY_TICKS after the module's
 * boot message, not as soon as the module is set up.
 *
 * The IF820 calibrates its external oscillator when it boots, and its firmware
 * is not stable until that is done, 2.95 s after the boot message (Infineon,
 * who advise waiting 3 s or more). At that moment it stops serving a BLE link
 * that is already up. The sensor keeps sending, the host receives nothing more,
 * and the link can time out. Bench, v1.4.16.16, a stream started as soon as the
 * link was up: 9 of 10 power-ons lost the link, always within 20 ms of the same
 * moment, while the MCU was idle. A link made after that moment is not affected.
 *
 * Classic does not wait: a link that was open, or being set up, at that moment
 * carried on as normal (DEV-1832, 19 power-ons).
 *
 * TIM6's 100 ms blink tick does the counting: it runs in sleep, and unlike an
 * RTC alarm it does not move when a host sets the clock. The first tick can
 * come at once, so 36 ticks is 3.5 to 3.6 s. */
#define BT_ADV_START_DELAY_TICKS   36U
/* How long to wait for the module's reply to a step before going on to the
 * next one, in 100 ms ticks. The whole list normally takes well under 0.1 s. */
#define BT_ADV_START_TIMEOUT_TICKS 20U
/* How often to run the list if a reply is missed. */
#define BT_ADV_START_ATTEMPTS      3U
/* If a reply is missed every time, the MCU reboots, which power-cycles the
 * module and sets it up again. It first waits for this long without a recording
 * or a host, in 100 ms ticks, so that it cuts neither short. */
#define BT_ADV_START_FAILED_TICKS  100U
/* Reboots in a row for this, or for a module that restarts while the list runs.
 * After them the unit carries on without Bluetooth, so that a faulty module
 * does not keep it restarting. */
#define BT_ADV_START_MAX_REBOOTS   2U
/* Ticks until advertising is due, 0 = not counting. */
static volatile uint8_t btAdvStartCountdown = 0;
/* Advertising is due; the main loop starts it. */
static volatile uint8_t btAdvStartDue = 0;
/* An advertising list is running. */
static volatile uint8_t btAdvStartRunning = 0;
/* Ticks left for the module's reply. */
static volatile uint8_t btAdvStartTimeout = 0;
/* A reply was missed in this run of the list. */
static volatile uint8_t btAdvStartReplyMissed = 0;
static volatile uint8_t btAdvStartAttemptsLeft = 0;
/* The BT_CONNECTION pin was high, meaning no host, when the list started. */
static volatile uint8_t btAdvStartPinWasHigh = 0;
/* An earlier run of the list did not get through it. */
static volatile uint8_t btAdvStartIsRerun = 0;
/* The list has ended with every reply seen. */
static volatile uint8_t btAdvStartSucceeded = 0;
/* A reply was missed on every attempt, and the ticks left until the reboot. */
static volatile uint8_t btAdvStartFailed = 0;
static volatile uint8_t btAdvStartFailedTicks = 0;
/* The list to run when advertising is due. NULL until the module has booted,
 * and for as long as BLE is off, as it is in SD sync, unless advertising then
 * had to be stopped (DEV-1832). */
static uint8_t *volatile btAdvStartSteps = NULL;

/* DEV-1832: put BLE advertising right when the module has started it by itself
 * in a state that it should not be in.
 *
 * Non-connectable: advertising is stopped and started again.
 *
 * The IF820 restarts its own advertising when a BLE link ends. If the host had
 * connected about 80 ms after advertising started, the module can go on
 * advertising during that link, and if the link then times out it restarts as
 * non-connectable. No host can connect over BLE after that until one connects
 * over Classic or the unit is power-cycled (bench, v1.4.16.16 and v1.4.18.18).
 *
 * The module reports it: the state in EVT_GAP_ADV_STATE_CHANGED is then 6,
 * where it is 3 for the connectable advertising that the MCU asks for. The
 * states follow wiced_bt_ble_advert_mode_e in Infineon's BTSDK, which has a
 * second non-connectable one, 5. So it is when either is the latest state and
 * no host is connected.
 *
 * On although BLE is off: advertising is stopped. The IF820 also starts it by
 * itself when a Classic link ends, within 30 ms (bench, v1.4.16.16). Not in SD
 * sync, where the radio goes off with the link and a command could collide with
 * the sync's own.
 *
 * It waits BT_ADV_RESTART_DELAY_TICKS first (100 ms ticks): stream bytes that
 * the module had not sent when the link went are read as the start of a
 * command, and the module drops them only about 1 s later. */
#define BT_ADV_STATE_OFF                       0U
#define BT_ADV_STATE_NON_CONNECTABLE_HIGH_DUTY 5U
#define BT_ADV_STATE_NON_CONNECTABLE_LOW_DUTY  6U
#define BT_ADV_RESTART_DELAY_TICKS             20U
/* After an unexpected module restart, in the same ticks: longer than
 * BT_MODULE_RESTART_SETTLE_S, so that nothing is sent before the MCU reboots */
#define BT_ADV_MODULE_RESTART_DELAY_TICKS      150U
/* The module's latest advertising state, and whether it has to be put right. */
static volatile uint8_t btAdvState = BT_ADV_STATE_OFF;
static volatile uint8_t btAdvStateWrong = 0;
/* Ticks left until advertising may be started or restarted. Held while a host
 * is connected, when the module may advertise as non-connectable and still
 * recover by itself. */
static volatile uint8_t btAdvRestartCountdown = 0;

static void BT_holdAdvStart(uint8_t ticks);
static void BT_endAdvStart(void);
static void BT_retryOrFailAdvStart(void);
static bool BT_countAdvStartReboot(void);

/* Set by the interrupt when it sees a sign, cleared once the alarm is armed. */
static volatile uint8_t btModuleRestartSeen = 0;
static const char *volatile btModuleRestartHow = "";
/* A sign came while the advertising list was running or owed, and the list has
 * not got through since. */
static volatile uint8_t btModuleRestartInAdvStart = 0;
/* The epoch the pending reboot alarm was armed under. */
static volatile uint32_t btModuleRestartEpoch = 0;

void BT_handleUnexpectedModuleBoot(const char *how)
{
  /* The guard and the flag are set in one interrupt-masked step: the BT UART
   * interrupt runs below the RTC alarm's priority, so without this an alarm-B
   * btDeinit() could stop the module (and bump the epoch, clearing the flag)
   * between the checks and the set, leaving a stale sign that a later
   * btInit() would service under the new epoch. Since DEV-1466 SD sync stops
   * the module from TASK_SD_SYNC_TICK, not from alarm B; the mask stays, as
   * it costs nothing and covers any stop from a higher-priority interrupt. */
  uint32_t primask = __get_PRIMASK();
  __disable_irq();
  /* The advertising list runs once the start-up is over, so a restart during it
   * is as unexpected as at any other time */
  if (!shimmerStatus.btIsInitialised || btModuleStopping
      || (isBtInitCmdsRunning() && !btAdvStartRunning) || isBtFactoryResetCmdsRunning())
  {
    __set_PRIMASK(primask);
    return;
  }
  if (btAdvStartRunning || btAdvStartDue)
  {
    /* The module has lost its set-up, which the reboot gives back. The start
     * stays owed in case there is no reboot, because the unit is sensing. It
     * counts as an attempt even if it has just been postponed: the module pulls
     * the BT_CONNECTION pin low while it restarts, as it does for a host. */
    if (btAdvStartDue && btAdvStartAttemptsLeft)
    {
      btAdvStartAttemptsLeft--;
    }
    btAdvStartDue = 0;
    BT_endAdvStart();
    btAdvState = BT_ADV_STATE_OFF;
    BT_retryOrFailAdvStart();
    btModuleRestartInAdvStart = 1;
  }
  BT_holdAdvStart(BT_ADV_MODULE_RESTART_DELAY_TICKS);
  btModuleRestartHow = how;
  btModuleRestartSeen = 1;
  __set_PRIMASK(primask);
  /* Wake the main loop, which may be in sleep-on-exit, so that
   * BT_serviceModuleRestart() runs. */
  HAL_PWR_DisableSleepOnExit();
}

/* btModuleEpoch is bumped from task context and from btDeinit(), which SD
 * sync reached from the RTC alarm-B interrupt until DEV-1466 (now from
 * TASK_SD_SYNC_TICK), so the read-modify-write is done with interrupts held
 * off. */
static void btBumpModuleEpoch(void)
{
  uint32_t primask = __get_PRIMASK();
  __disable_irq();
  btModuleEpoch++;
  /* A sign recorded before this deliberate stop/start belongs to the module
   * being stopped; it must not arm a reboot under the new epoch. */
  btModuleRestartSeen = 0;
  /* DEV-1824: so does an advertising start that is still to come */
  btAdvStartCountdown = 0;
  btAdvStartDue = 0;
  btAdvStartRunning = 0;
  btAdvStartTimeout = 0;
  btAdvStartIsRerun = 0;
  btAdvStartSucceeded = 0;
  btAdvStartFailed = 0;
  btModuleRestartInAdvStart = 0;
  btAdvStartSteps = NULL;
  btAdvState = BT_ADV_STATE_OFF;
  btAdvStateWrong = 0;
  __set_PRIMASK(primask);
}

void BT_serviceModuleRestart(void)
{
  /* Claim the sign and snapshot what goes with it in one step: a sign the
   * interrupt raises after this still sets the flag again, and re-arms the
   * alarm on the next pass, so the reboot always follows the LAST sign. The
   * epoch is recorded only when a sign is claimed - recording it on every
   * pass would re-validate an alarm a deliberate stop/start has superseded. */
  uint32_t primask = __get_PRIMASK();
  __disable_irq();
  uint8_t seen = btModuleRestartSeen;
  const char *how = btModuleRestartHow;
  if (seen)
  {
    btModuleRestartSeen = 0;
    btModuleRestartEpoch = btModuleEpoch;
  }
  __set_PRIMASK(primask);

  if (!seen)
  {
    return;
  }
  printf("BT module restarted unexpectedly (%s) - MCU reboot in %us\r\n", how,
      (unsigned) BT_MODULE_RESTART_SETTLE_S);
  RTC_setAlarmRebootAfterBtModuleRestart(BT_MODULE_RESTART_SETTLE_S);
}

/* The RTC alarm armed above has fired: the module has had time to finish
 * switching images. Skipped while sensing, like reboot-on-disconnect, so a
 * recording is never truncated; the module then stays unusable until the
 * sensor restarts, which is no worse than before. */
void BT_rebootAfterModuleRestart(void)
{
  if (btModuleRestartEpoch != btModuleEpoch)
  {
    /* The module has been deliberately stopped or restarted since this was
     * armed, which superseded the recovery. */
    return;
  }
  if (shimmerStatus.sensing)
  {
    printf("BT module restart: sensing, so not rebooting - the module stays "
           "unusable until the sensor restarts\r\n");
    return;
  }
  /* A module that restarts whenever its radio starts would otherwise have the
   * MCU reboot for ever */
  if (btModuleRestartInAdvStart && !BT_countAdvStartReboot())
  {
    return;
  }
  printf("BT module restart: rebooting the MCU to re-provision it\r\n");
  platform_reset();
}

/* The boot banner carries the application version as "E=" + 8 hex digits
 * (e.g. E=01041212 = v1.4.18.18), the same 32-bit value GET_FIRMWARE_VERSION
 * returns, so both paths feed BT_isFirmwareVersionAtLeast(). Parsing it here
 * makes the data path known BEFORE the parse-mode step - on every boot list,
 * including the subsequent-boot one that never queries the version. */
static void BT_parseFwVersionFromBootBanner(const char *msg)
{
  const char *e = strstr(msg, "BOOT,");
  e = e ? strstr(e, "E=") : 0;
  if (e)
  {
    char *end = 0;
    unsigned long app = strtoul(e + 2, &end, 16);
    if (end == e + 10)
    {
      rsp_system_query_firmware_version.app = (uint32_t) app;
      return;
    }
  }
  printf("BT: module FW version not found in boot banner - assuming legacy "
         "module\r\n");
}

/* The module's build name, for GET_BT_VERSION_STR (DEV-1510). Every v1.4.18.18
 * build reports the same app version (E=01041212), so only the boot banner's
 * F= text tells them apart. Infineon's test builds put a name between the
 * version and the build date, e.g.
 *   F=EZ-Serial-VELA_IF820_INT_DVK V1.4.18.18 test_251 Nov 19 2026 05:21:19
 * while public releases go straight to the date
 *   F=EZ-Serial-VELA_IF820_INT_DVK V1.4.18.18 Nov 16 2025 11:37:32
 * so the name is empty for a release, or when the banner has no version. */
#define BT_BUILD_TAG_MAX_LEN 16U
static char btModuleBuildTag[BT_BUILD_TAG_MAX_LEN + 1U];

static bool btIsMonthAbbreviation(const char *s, size_t len)
{
  static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  if (len != 3U)
  {
    return false;
  }
  for (size_t i = 0; i < sizeof(months) - 1U; i += 3U)
  {
    if (strncmp(&months[i], s, 3U) == 0)
    {
      return true;
    }
  }
  return false;
}

static void BT_parseBuildTagFromBootBanner(const char *msg)
{
  btModuleBuildTag[0] = '\0';
  const char *p = strstr(msg, "BOOT,");
  p = p ? strstr(p, "F=") : NULL;
  if (p == NULL)
  {
    return;
  }
  const char *lineEnd = p + strcspn(p, "\r\n");
  /* The version token: " V" and a digit, on the banner's own line */
  while (p < lineEnd && !(p[0] == ' ' && p[1] == 'V' && p[2] >= '0' && p[2] <= '9'))
  {
    p++;
  }
  if (p >= lineEnd)
  {
    return;
  }
  p += 1U + strcspn(p + 1, " \r\n");
  while (p < lineEnd && *p == ' ')
  {
    p++;
  }
  size_t len = strcspn(p, " \r\n");
  if (len == 0U || btIsMonthAbbreviation(p, len))
  {
    return;
  }
  if (len > BT_BUILD_TAG_MAX_LEN)
  {
    len = BT_BUILD_TAG_MAX_LEN;
  }
  memcpy(btModuleBuildTag, p, len);
  btModuleBuildTag[len] = '\0';
}

/* THE POLICY. Transparent bridge everywhere except v1.4.17.x, a bench-only
 * module release that never ships, which keeps SPP_SEND framing.
 *
 * v1.4.18.x went to SPP_SEND because its transparent bridge sent one UART byte
 * per RFCOMM frame (~0.4 KB/s). That turned out to be the SPP MTU an OTA from
 * v1.4.16.16 leaves at 0 (DEV-1173), not the bridge. Infineon's test_251 runs
 * at full speed with that stale MTU (and the stale 0x04E field of DEV-1350),
 * so the boot repairs this firmware had for the v1.4.18.18 release and the
 * test_254/test_255 images, none of which shipped, were removed (DEV-1510).
 * On those three builds a module upgraded from v1.4.16.16 is slow again. With
 * a valid MTU the transparent bridge ran at about 76 KB/s on the v1.4.18.18
 * release and about 150-170 KB/s on the test images, against about 70-75 KB/s
 * for SPP_SEND framing, which on v1.4.18.x also holds back the last two frames
 * of a burst. Later releases are assumed to keep the bridge working; exclude
 * any that regress here. */
static void BT_selectDataPath(void)
{
  bool isV1_4_17 = BT_isFirmwareVersionAtLeast(1, 4, 17)
      && !BT_isFirmwareVersionAtLeast(1, 4, 18);
  btTransparentMode = isV1_4_17 ? 0 : 1;
}

/* SBTP (bt_set_parameters) flags, from module firmware v1.4.17:
 * - Bit 0 disables sniff mode.
 * - Bit 1 makes the module accept incoming BR/EDR connections as slave instead
 *   of requesting the master role, so a PC can hold more than three links
 *   (DEV-742). Images without it, the v1.4.18.18 release included, accept and
 *   ignore it.
 * - Bit 2 (Infineon's test_251) turns off the classic SPP throughput
 *   optimization: a wait that holds a short write from this MCU ~30 ms to fill
 *   an RFCOMM frame. The wait puts an SD-sync centre's time ~50 ms late at
 *   every node (DEV-1468), and every short reply to a host waits for it too:
 *   46-55 ms per command against ~6 ms with the bit set. Setting it costs
 *   about 17% of the classic data-rate test (154 against 128 KB/s on a
 *   Shimmer3R, the same as v1.4.16.16), and nothing on 1024 Hz streams, four
 *   at once included, or on BLE (bench, 19 Nov 2026). So it is always set
 *   (DEV-1510).
 *   Images without the bit refuse the whole command when it is set (020C:
 *   v1.4.16.16, the v1.4.18.18 release, test_254), so a refusal is retried
 *   once without it, and the bit is not sent again until the MCU restarts
 *   (btSbtpNoHoldRefused). That also covers a module taken back from test_251
 *   to an older image: the old image boots with the stored 07 and works, the
 *   STOP_BT_ADVERTISING step's echo of it is refused and resent without bit 2,
 *   and START_BT_ADVERTISING then stores that image's own flags.
 *
 * The flags are stored in the module's flash at first boot, written only when
 * the read-back differs, so it costs one flash write per change. That is done
 * by STORE_BT_FLAGS and not left to START_BT_ADVERTISING, which an SD sync unit
 * never reaches: it stops the module as soon as its configuration is loaded,
 * and the list that starts the module for a sync round sends no flags. */
#define BT_SBTP_FLAG_SNIFF_OFF   0x01U
#define BT_SBTP_FLAG_SLAVE_ROLE  0x02U
#define BT_SBTP_FLAG_NO_SPP_HOLD 0x04U
static bool btSbtpNoHoldRefused;
static uint8_t btSbtpFlagsSent;
static bool btSbtpSentToFlash;

static uint8_t BT_sbtpFlags(void)
{
  if (!BT_isFirmwareVersionAtLeast(1, 4, 17))
  {
    return 0U;
  }
  uint8_t flags = BT_SBTP_FLAG_SNIFF_OFF | BT_SBTP_FLAG_SLAVE_ROLE;
  if (!btSbtpNoHoldRefused)
  {
    flags |= BT_SBTP_FLAG_NO_SPP_HOLD;
  }
  return flags;
}

/* SBTP with the parameters read back by GBTP and the given flags */
static void BT_sendSbtp(uint8_t flags, bool toFlash)
{
  btSbtpFlagsSent = flags;
  btSbtpSentToFlash = toFlash;
  setExpectedResponse(EZS_IDX_RSP_BT_SET_PARAMETERS);
  if (toFlash)
  {
    ezs_fcmd_bt_set_parameters(rsp_bt_get_parameters.link_super_time_out,
        rsp_bt_get_parameters.discoverable, rsp_bt_get_parameters.connectable, flags,
        rsp_bt_get_parameters.scn, rsp_bt_get_parameters.active_bt_discoverability,
        rsp_bt_get_parameters.active_bt_connectability);
  }
  else
  {
    ezs_cmd_bt_set_parameters(rsp_bt_get_parameters.link_super_time_out,
        rsp_bt_get_parameters.discoverable, rsp_bt_get_parameters.connectable, flags,
        rsp_bt_get_parameters.scn, rsp_bt_get_parameters.active_bt_discoverability,
        rsp_bt_get_parameters.active_bt_connectability);
  }
}

uint8_t *btInitCmdsSteps;
volatile uint8_t btInitCmdsRunning, btInitCmdsStep, btInitCmdsStepIdx, btFactoryResetCmdsRunning;
uint8_t btNameTypeBeingRead;
volatile bool btIsFactoryResetted, btCysppState, btUartSettingsChanged;

/* Runs the step that sent the last command again: its response handler has
 * found a reason to resend it differently (btSbtpNoHoldRefused). */
static void BT_repeatLastInitStep(void)
{
  if (btInitCmdsStepIdx > 0U)
  {
    btInitCmdsStepIdx--;
    btInitCmdsStep = btInitCmdsSteps[btInitCmdsStepIdx];
  }
}

static uint8_t btBootStagesFirstBoot[] = { WAIT_FOR_BOOT_STAGE1, WAIT_FOR_BOOT_STAGE2,
  ENTER_BINARY_MODE, UPDATE_UART_SETTINGS_STAGE1, UPDATE_UART_SETTINGS_STAGE2,
  UPDATE_UART_SETTINGS_STAGE3, UPDATE_UART_SETTINGS_STAGE4, UPDATE_UART_SETTINGS_STAGE5,
  PING, GET_FIRMWARE_VERSION, GET_BT_PARAMETERS, STORE_BT_FLAGS, STOP_BT_ADVERTISING,
  STOP_BLE_ADVERTISING_STAGE1, STOP_BLE_ADVERTISING_STAGE2, GET_BT_DEVICE_CLASS,
  SET_BT_DEVICE_CLASS, GET_BT_MAC_ID, UPDATE_LOCAL_ADVERTISING_NAMES,
  GET_DEVICE_NAME_BT, SET_DEVICE_NAME_BT, GET_DEVICE_NAME_BLE, SET_DEVICE_NAME_BLE,
  SET_BLE_ADV_DATA, SET_BLE_SR_DATA, GET_TX_POWER, SET_TX_POWER,
#if USE_GET_SET_SYSTEM_SLEEP_PARAM
  GET_SYSTEM_SLEEP_PARAMETERS, SET_SYSTEM_SLEEP_PARAMETERS,
#endif
  GET_SMP_PRIVACY_MODE, SET_SMP_PRIVACY_MODE,
#if USE_GET_SET_ADV_PARAM
  GET_ADVERTISING_PARAMETERS, SET_ADVERTISING_PARAMETERS,
#endif
  GET_CONN_PARAMETERS, SET_CONN_PARAMETERS, GET_SECURITY_PARAMETERS, SET_SECURITY_PARAMETERS,
  GET_PIN_CODE, SET_PIN_CODE, SET_CYSPP_PACKETIZATION, START_BT_ADVERTISING,
  /* BLE advertising is started later, from btBootStagesStartBleAdvertising */
  FINISH };

/* DEV-1824: run from the main loop by BT_serviceDeferredAdvStart() once the
 * module has had time to calibrate its oscillator, unless BLE is off */
static uint8_t btBootStagesStartBleAdvertising[]
    = { START_BLE_ADVERTISING_STAGE1, START_BLE_ADVERTISING_STAGE2, FINISH };
#define BT_START_BLE_ADV_IDX_FINISH 2U

/* DEV-1832: run from the same place, when BLE advertising has become
 * non-connectable, or is on although BLE is off. The start steps do nothing
 * while BLE is off. */
static uint8_t btBootStagesRestartBleAdvertising[]
    = { STOP_BLE_ADVERTISING_STAGE1, STOP_BLE_ADVERTISING_STAGE2,
        START_BLE_ADVERTISING_STAGE1, START_BLE_ADVERTISING_STAGE2, FINISH };
#define BT_RESTART_ADV_IDX_AFTER_STOP 2U

static uint8_t btBootStagesSubsequentBoot[] = { WAIT_FOR_BOOT_STAGE1,
  WAIT_FOR_BOOT_STAGE2, /* PING,*/
  ENTER_BINARY_MODE,
  /* The module starts advertising over BLE by itself each time it boots. It
   * stops here for good if BLE is off, as it is in SD sync, and otherwise until
   * btBootStagesStartBleAdvertising runs. Only the reply is waited for, not the
   * change of state, so that a module that is not advertising cannot hold up a
   * sync. It has to come before SET_SECURITY_PARAMETERS, which falls through to
   * the steps below it in btInitCommands() when it has nothing to set. */
  STOP_BLE_ADVERTISING_STAGE1, GET_SECURITY_PARAMETERS,
  SET_SECURITY_PARAMETERS, //Any command to get module into binary command mode. Added set, get security parameters here to get SD sync working
  FINISH };

static uint8_t btBootStagesFactoryReset[] = { WAIT_FOR_BOOT_STAGE1,
  WAIT_FOR_BOOT_STAGE2, ENTER_BINARY_MODE, GET_BT_MAC_ID, FR_BACKUP_BT_MAC_ID,
  FACTORY_RESET, FR_WAIT_FOR_REBOOT_AFTER_FR, FR_UPDATE_UART,
  /* After /RFAC the module reboots on its factory UART settings (115200) and
   * in its factory parse mode - on v1.4.17+ text with no auto-parse - and it
   * takes more than 3 s to do so (bench, 10E0 on v1.4.18.18: the banner's
   * tail arrived after a 3 s wait). So switch to 115200 straight away, wait
   * for the boot banner as a normal boot does, and only then enter binary
   * mode. Commands sent into a module still rebooting are lost. */
  WAIT_FOR_BOOT_STAGE1, WAIT_FOR_BOOT_STAGE2, ENTER_BINARY_MODE, FR_PING,
  FR_RESET_BT_MAC_ID, FR_VERIFY_BT_MAC_ID, FR_CHECK_BT_MAC_ID, FINISH };

/* The MAC a factory reset restores. It always comes from the EEPROM backup
 * record, never straight from the module, so a reset that is interrupted
 * after /RFAC (power loss, watchdog, a baud-rate retry that restarts the
 * steps) still restores the original address on the next attempt. */
static uint8_t btMacToRestore[6];
static volatile bool btFactoryResetMacRestored;

void (*btIsInitialised_cb)(void);

/* Composes a length-prefixed advertising name "<prefix>-XXXX<suffix>" into
 * buf using the MAC ID bytes from rsp_system_get_bluetooth_address. The
 * prefix comes from the EEPROM brand record. */
static void
buildAdvName(char *buf, const char *prefix, uint8_t prefixMaxChars, const char *suffix);

static char hexdigit2int(uint8_t xd)
{
  if (xd <= 9)
  {
    return xd + '0';
  }
  if (xd == 10)
  {
    return 'A';
  }
  if (xd == 11)
  {
    return 'B';
  }
  if (xd == 12)
  {
    return 'C';
  }
  if (xd == 13)
  {
    return 'D';
  }
  if (xd == 14)
  {
    return 'E';
  }
  if (xd == 15)
  {
    return 'F';
  }
  return '0';
}

static void buildAdvName(char *buf, const char *prefix, uint8_t prefixMaxChars, const char *suffix)
{
  uint8_t len = 1; /* index 0 holds the length prefix */
  uint8_t i;

  for (i = 0; i < prefixMaxChars && prefix[i] != '\0'; i++)
  {
    buf[len++] = prefix[i];
  }
  buf[len++] = '-';
  buf[len++] = hexdigit2int((rsp_system_get_bluetooth_address.address.addr[1] >> 4) & 0x0F);
  buf[len++] = hexdigit2int((rsp_system_get_bluetooth_address.address.addr[1]) & 0x0F);
  buf[len++] = hexdigit2int((rsp_system_get_bluetooth_address.address.addr[0] >> 4) & 0x0F);
  buf[len++] = hexdigit2int((rsp_system_get_bluetooth_address.address.addr[0]) & 0x0F);
  for (i = 0; suffix[i] != '\0'; i++)
  {
    buf[len++] = suffix[i];
  }
  buf[0] = (char) (len - 1); /* uint8a_t length byte (excludes itself) */
  buf[len] = '\0';           /* NUL so &buf[1] works as a strstr() needle */
}

static void printHex(uint8_t *data, uint8_t bytes, uint8_t reverse, char separator)
{
  if (reverse)
  {
    data += bytes;
  }
  while (bytes)
  {
    if (reverse)
    {
      data--;
    }
    //printf(((*data >> 4) & 0xF) < 10 ? ('0' + ((*data >> 4) & 0xF)) : ('A' - 10 + ((*data >> 4) & 0xF)));
    //printf(( *data       & 0xF) < 10 ? ('0' + ( *data       & 0xF)) : ('A' - 10 + ( *data       & 0xF)));

    printf("%c",
        ((*data >> 4) & 0xF) < 10 ? ('0' + ((*data >> 4) & 0xF)) :
                                    ('A' - 10 + ((*data >> 4) & 0xF)));
    printf("%c", (*data & 0xF) < 10 ? ('0' + (*data & 0xF)) : ('A' - 10 + (*data & 0xF)));

    if (!reverse)
    {
      data++;
    }
    bytes--;
    if (bytes && separator)
    {
      printf("%c", separator);
    }
  }
}

void btInit(void)
{
  btModuleStopping = 0;
  btBumpModuleEpoch();
  btInitCmdsStepIdx = 0;
  btInitCmdsStep = WAIT_FOR_BOOT_STAGE1;

  initBtPins();
  //Enable BT power
  setBtPower(1);
  //TODO Delay found to be needed, unsure why. Arbitrary value of 10ms used.
  HAL_Delay(10);
  Board_BT_LP_MODE(1);
  Board_BT_CP_ROLE(1);

  uint32_t baudRate = ShimBt_getBtBaudRateToUse();
  uint8_t hwFlowControl = baudRate == 115200 ? 0 : FLOW_CONTROL;
  SHIMMER_PRINTF("BT Init: Baud=%lu, HW Flow Control=%d\r\n", baudRate, hwFlowControl);
  BtUart_init(baudRate, hwFlowControl);

  resetEzsPendingResponse();

  /* initialize EZ-Serial interface and callbacks */
  EZSerial_Init(appHandler, appOutput, appInput);

  //TODO Delay found to be needed, unsure why. Arbitrary value of 10ms used.
  HAL_Delay(10);
  /* Setting DMA waiting for first char from BT module */
  setBtRxDmaWaitingForResponse(1);
  /* Allow BT module to boot */
  Board_BT_RST_N(1);

  btInitCommands();
}

void btDeinit(void)
{
  btModuleStopping = 1;
  btBumpModuleEpoch();
  setBtPower(0);
  btUart_deint();
  deinitBtPins();
}

//TODO set appropriate values for setDmaRx() calls
void btInitCommands(void)
{
  if (btInitCmdsStep == WAIT_FOR_BOOT_STAGE1)
  {
    incrementBtInitCmdsStep();
    //Only ASCII boot message currently working so had to implement our own
    //approach setExpectedResponse(EZS_IDX_RSP_SYSTEM_REBOOT);
    setWaitingForBtBoot(1);
    return;
  }

  if (btInitCmdsStep == WAIT_FOR_BOOT_STAGE2)
  {
    incrementBtInitCmdsStep();
    setWaitingForBtBoot(0);
    printf("Boot Msgs=\r\n%s", getBtBootMsgPtr());

    BT_parseFwVersionFromBootBanner(getBtBootMsgPtr());
    BT_parseBuildTagFromBootBanner(getBtBootMsgPtr());
    BT_selectDataPath();
    printf("BT data path: %s (module app version %08lX%s%s)\r\n",
        btTransparentMode ? "transparent bridge" : "SPP_SEND framing",
        (unsigned long) rsp_system_query_firmware_version.app,
        btModuleBuildTag[0] ? ", build " : "", btModuleBuildTag);
    if (!btFactoryResetCmdsRunning && ShimBt_isBleCurrentlyEnabled())
    {
      btAdvStartSteps = &btBootStagesStartBleAdvertising[0];
      btAdvStartAttemptsLeft = BT_ADV_START_ATTEMPTS;
      btAdvStartCountdown = BT_ADV_START_DELAY_TICKS;
    }
  }

  if (btInitCmdsStep == ENTER_BINARY_MODE)
  {
    incrementBtInitCmdsStep();
    if (btTransparentMode && !BT_isFirmwareVersionAtLeast(1, 4, 17))
    {
      /* Legacy module (< v1.4.17): auto-parse is on and transparent is its
       * default, so binary commands work without an SPPM step - the exact
       * sequence production v1.01.012 has always run on v1.4.16.16. Sending
       * the text SPPM here was never shown to work on those modules. */
      printf("Enter Binary Mode: not needed on legacy module\r\n");
    }
    else
    {
      /* Binary mode, with classic SPP either transparent (M=1) or
       * non-transparent SPP_SEND framing (M=3). v1.4.17+ modules boot in text
       * mode with no auto-parse, so they need this step on either data path -
       * skipping it leaves every binary command that follows unanswered.
       * The command is text, sent before the module is in binary mode. Its
       * length drives both the transmit and the count of echoed bytes to
       * skip, so take both from the literal rather than repeating a magic 10 -
       * a mismatch would either leave unparseable bytes in the RX stream or
       * skip into the following packet. */
      static const char sppmSetBinaryTransparent[] = "SPPM,M=1\r\n";
      static const char sppmSetBinaryNonTransparent[] = "SPPM,M=3\r\n";
      _Static_assert(sizeof(sppmSetBinaryTransparent) == sizeof(sppmSetBinaryNonTransparent),
          "both SPPM commands must share one length");
      const char *sppmCmd = btTransparentMode ? sppmSetBinaryTransparent :
                                                sppmSetBinaryNonTransparent;
      const uint16_t sppmLen = (uint16_t) (sizeof(sppmSetBinaryNonTransparent) - 1U);

      printf("Enter Binary Mode (%.*s)\r\n", (int) (sppmLen - 2), sppmCmd);

      /* Arm the RX skip and the expected response only once the command is
       * actually on its way. appOutput() can refuse - a response is still
       * pending, or HAL_UART_Transmit_IT failed - and arming first meant a
       * refusal left skippingBytesCount swallowing the next bytes of real RX
       * traffic and expectedResponseIdx waiting on a response that would
       * never arrive, which stalls a boot sequence that has no timeout. */
      if (appOutput(sppmLen, (const uint8_t *) sppmCmd) == EZS_OUTPUT_RESULT_DATA_WRITTEN)
      {
        setExpectedResponse(EZS_IDX_RSP_PROTOCOL_SET_PARSE_MODE);
        /* Skip the echoed command - EZ-Serial cannot parse it */
        setSkippingBytesCount((uint8_t) sppmLen);
        return;
      }

      /* Nothing was sent, so nothing will answer. Fall through to the next
       * boot step rather than waiting on a phantom response: the module is
       * still in its power-on parse mode, so the binary commands that follow
       * will fail visibly instead of the sequence hanging silently. */
      printf("Enter Binary Mode: SPPM send REFUSED - module left in "
             "power-on parse mode\r\n");
    }
  }

  if (btInitCmdsStep == UPDATE_UART_SETTINGS_STAGE1)
  {
    incrementBtInitCmdsStep();

    printf("Update UART Stage1\r\n");
    setExpectedResponse(EZS_IDX_RSP_SYSTEM_GET_UART_PARAMETERS);
    ezs_cmd_system_get_uart_parameters(UART_TYPE_PUART);
    return;
  }

  if (btInitCmdsStep == UPDATE_UART_SETTINGS_STAGE2)
  {
    incrementBtInitCmdsStep();
    printf("Current Baud=%lu\r\n", rxPayloadPtr->rsp_system_get_uart_parameters.baud);
    btUartSettingsChanged = false;
    //No need to set if the current settings are correct.
    if (memcmp(&rsp_system_get_uart_parameters_ref.result,
            &rxPayloadPtr->rsp_system_get_uart_parameters.result,
            sizeof(rsp_system_get_uart_parameters_ref))
        != 0)
    {
      printf("Update UART Stage2\r\n");
      uint32_t baudToUse = rsp_system_get_uart_parameters_ref.baud;
#if SUPPORT_SR48_6_0
      if (ShimBrd_isBoardSr48_6_0())
      {
        baudToUse = BAUD_TO_USE_SR48_6_0;
      }
#endif //SUPPORT_SR48_6_0
      uint8_t flowCtrl = baudToUse == 115200 ? 0 : FLOW_CONTROL;

      printf("Setting Baud to %lu\r\n", baudToUse);
      btUartSettingsChanged = true;
      setExpectedResponse(EZS_IDX_RSP_SYSTEM_SET_UART_PARAMETERS);
      ezs_cmd_system_set_uart_parameters(baudToUse,
          rsp_system_get_uart_parameters_ref.autobaud,
          rsp_system_get_uart_parameters_ref.autocorrect, flowCtrl,
          rsp_system_get_uart_parameters_ref.databits,
          rsp_system_get_uart_parameters_ref.parity,
          rsp_system_get_uart_parameters_ref.stopbits, UART_TYPE_PUART);
      return;
    }
  }

  if (btInitCmdsStep == UPDATE_UART_SETTINGS_STAGE3)
  {
    incrementBtInitCmdsStep();
    if (btUartSettingsChanged)
    {
      printf("Update UART Stage3\r\n");
      uint32_t baudToUse = rsp_system_get_uart_parameters_ref.baud;
#if SUPPORT_SR48_6_0
      if (ShimBrd_isBoardSr48_6_0())
      {
        baudToUse = BAUD_TO_USE_SR48_6_0;
      }
#endif //SUPPORT_SR48_6_0
      uint8_t flowCtrl = baudToUse == 115200 ? 0 : FLOW_CONTROL;
      BtUart_update(baudToUse, flowCtrl);
    }
  }

  if (btInitCmdsStep == UPDATE_UART_SETTINGS_STAGE4)
  {
    if (btUartSettingsChanged)
    {
      /* Experimentally it was found that a delay was needed after the baud rate
       * is updated and before more commands are sent to the module, otherwise
       * the module reboots. We can't call HAL_delay here as it's being called
       * from an interrupt so this is done back in main.c */
      printf("Update UART Stage4\r\n");
      return;
    }
    else
    {
      incrementBtInitCmdsStep();
    }
  }

  if (btInitCmdsStep == UPDATE_UART_SETTINGS_STAGE5)
  {
    incrementBtInitCmdsStep();
    if (btUartSettingsChanged)
    {
      printf("Update UART Stage5\r\n");

      uint32_t baudToUse = rsp_system_get_uart_parameters_ref.baud;
#if SUPPORT_SR48_6_0
      if (ShimBrd_isBoardSr48_6_0())
      {
        baudToUse = BAUD_TO_USE_SR48_6_0;
      }
#endif //SUPPORT_SR48_6_0
      uint8_t flowCtrl = baudToUse == 115200 ? 0 : FLOW_CONTROL;

      setExpectedResponse(EZS_IDX_RSP_SYSTEM_SET_UART_PARAMETERS);
      ezs_fcmd_system_set_uart_parameters(baudToUse,
          rsp_system_get_uart_parameters_ref.autobaud,
          rsp_system_get_uart_parameters_ref.autocorrect, flowCtrl,
          rsp_system_get_uart_parameters_ref.databits,
          rsp_system_get_uart_parameters_ref.parity,
          rsp_system_get_uart_parameters_ref.stopbits, UART_TYPE_PUART);

      //setExpectedResponse(EZS_IDX_RSP_SYSTEM_STORE_CONFIG);
      //ezs_cmd_system_store_config();

      btUartSettingsChanged = false;
      return;
    }
  }

  if (btInitCmdsStep == PING)
  {
    printf("Ping\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_RSP_SYSTEM_PING);
    ezs_cmd_system_ping();
    return;
  }

  if (btInitCmdsStep == GET_BT_PARAMETERS)
  {
    printf("Get BT Parameters\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_RSP_BT_GET_PARAMETERS);
    ezs_cmd_bt_get_parameters();
    return;
  }

  if (btInitCmdsStep == STORE_BT_FLAGS)
  {
    incrementBtInitCmdsStep();

    /* See BT_sbtpFlags: 07 on v1.4.17+, 03 on a module that refused bit 2,
     * 00 below v1.4.17 */
    uint8_t flags = BT_sbtpFlags();
    if (rsp_bt_get_parameters.flags != flags)
    {
      printf("Persisting SBTP flags %02X to module flash\r\n", flags);
      /* The command stores all of the parameters, so they have to be the ones
       * to boot with: discoverable and connectable, which SD sync relies on.
       * They are also in force until the next step, as they have been since
       * the module booted. */
      rsp_bt_get_parameters.discoverable = BT_DISC_MODE_GENERAL_DISCOVERABLE;
      rsp_bt_get_parameters.connectable = BT_CONN_MODE_CONNECTABLE;
      BT_sendSbtp(flags, true);
      return;
    }
  }

  if (btInitCmdsStep == STOP_BT_ADVERTISING)
  {
    printf("Stop BT Advertising\r\n");
    incrementBtInitCmdsStep();

    rsp_bt_get_parameters.discoverable = BT_DISC_MODE_NOT_DISCOVERABLE;
    rsp_bt_get_parameters.connectable = BT_CONN_MODE_NOT_CONNECTABLE;
    /* The flags as read back, minus any the module has already refused */
    uint8_t flags = rsp_bt_get_parameters.flags;
    if (btSbtpNoHoldRefused)
    {
      flags &= (uint8_t) ~BT_SBTP_FLAG_NO_SPP_HOLD;
    }
    BT_sendSbtp(flags, false);
    return;
  }

  if (btInitCmdsStep == STOP_BLE_ADVERTISING_STAGE1)
  {
    printf("Stop BLE Advertising\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_RSP_GAP_STOP_ADV);
    ezs_cmd_gap_stop_adv();
    return;
  }

  if (btInitCmdsStep == STOP_BLE_ADVERTISING_STAGE2)
  {
    printf("Wait for BLE stop\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_EVT_GAP_ADV_STATE_CHANGED);
    return;
  }

  if (btInitCmdsStep == GET_FIRMWARE_VERSION)
  {
    printf("Get FW Version\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_RSP_SYSTEM_QUERY_FIRMWARE_VERSION);
    ezs_cmd_system_query_firmware_version();
    return;
  }

  if (btInitCmdsStep == GET_BT_DEVICE_CLASS)
  {
    printf("Get BT Device Class\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_RSP_BT_GET_DEVICE_CLASS);
    ezs_cmd_bt_get_device_class();
    return;
  }

  if (btInitCmdsStep == SET_BT_DEVICE_CLASS)
  {
    incrementBtInitCmdsStep();
    if (rxPayloadPtr->rsp_bt_get_device_class.cod != BT_DEVICE_CLASS_SPP)
    {
      printf("Set BT Device Class\r\n");
      setExpectedResponse(EZS_IDX_RSP_BT_SET_DEVICE_CLASS);
      ezs_fcmd_bt_set_device_class(BT_DEVICE_CLASS_SPP);
      return;
    }
  }

  if (btInitCmdsStep == GET_BT_MAC_ID)
  {
    printf("Get BT address\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_RSP_SYSTEM_GET_BLUETOOTH_ADDRESS);
    ezs_cmd_system_get_bluetooth_address();
    return;
  }

  if (btInitCmdsStep == UPDATE_LOCAL_ADVERTISING_NAMES)
  {
    printf("Update local advertising name\r\n");
    incrementBtInitCmdsStep();
    buildAdvName(advNameBt, ShimEeprom_getBrandBtClassic(),
        EEPROM_BRAND_BT_CLASSIC_MAX_CHARS, ADV_NAME_SUFFIX_BT);
    buildAdvName(advNameBle, ShimEeprom_getBrandBle(),
        EEPROM_BRAND_BLE_MAX_CHARS, ADV_NAME_SUFFIX_BLE);
    buildBleAdvPayloads();
  }

  if (btInitCmdsStep == GET_DEVICE_NAME_BT)
  {
    printf("Get Device Name BT\r\n");
    incrementBtInitCmdsStep();
    btNameTypeBeingRead = DEVICE_TYPE_BT;
    setExpectedResponse(EZS_IDX_RSP_GAP_GET_DEVICE_NAME);
    ezs_cmd_gap_get_device_name(DEVICE_TYPE_BT);
    return;
  }

  if (btInitCmdsStep == SET_DEVICE_NAME_BT)
  {
    incrementBtInitCmdsStep();
    if (!strstr((char *) &rsp_gap_get_device_name_bt.name.data[0], &advNameBt[1]))
    {
      printf("Set Device Name BT\r\n");
      setExpectedResponse(EZS_IDX_RSP_GAP_SET_DEVICE_NAME);
      ezs_fcmd_gap_set_device_name(DEVICE_TYPE_BT, &advNameBt[0]);
      return;
    }
  }

  if (btInitCmdsStep == GET_DEVICE_NAME_BLE)
  {
    printf("Get Device Name BLE\r\n");
    incrementBtInitCmdsStep();
    btNameTypeBeingRead = DEVICE_TYPE_BLE;
    setExpectedResponse(EZS_IDX_RSP_GAP_GET_DEVICE_NAME);
    ezs_cmd_gap_get_device_name(DEVICE_TYPE_BLE);
    return;
  }

  //TODO BLE advertising name won't update on-the-fly, need to either stop adv before name change and then start again or use F cmd and reset module.
  if (btInitCmdsStep == SET_DEVICE_NAME_BLE)
  {
    incrementBtInitCmdsStep();
    if (!strstr((char *) &rsp_gap_get_device_name_ble.name.data[0], &advNameBle[1]))
    {
      printf("Set Device Name BLE\r\n");
      setExpectedResponse(EZS_IDX_RSP_GAP_SET_DEVICE_NAME);
      ezs_fcmd_gap_set_device_name(DEVICE_TYPE_BLE, &advNameBle[0]);
      return;
    }
  }

  if (btInitCmdsStep == SET_BLE_ADV_DATA)
  {
    incrementBtInitCmdsStep();
    printf("Set BLE ADV data\r\n");
    setExpectedResponse(EZS_IDX_RSP_GAP_SET_ADV_DATA);
    /* RAM scope, deliberately: this step runs unconditionally in every
     * first-boot sequence, and the module cannot start advertising before that
     * sequence finishes, so persistence buys nothing - a flash-scoped write
     * here would burn module config-flash endurance once per power-up. */
    ezs_cmd_gap_set_adv_data(&bleAdvData[0]);
    return;
  }

  if (btInitCmdsStep == SET_BLE_SR_DATA)
  {
    incrementBtInitCmdsStep();
    printf("Set BLE scan-response data\r\n");
    setExpectedResponse(EZS_IDX_RSP_GAP_SET_SR_DATA);
    /* RAM scope - same reasoning as the advertisement data above. */
    ezs_cmd_gap_set_sr_data(&bleSrData[0]);
    return;
  }

  if (btInitCmdsStep == GET_TX_POWER)
  {
    printf("Get TX Power\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_RSP_SYSTEM_GET_TX_POWER);
    ezs_cmd_system_get_tx_power();
    return;
  }

  if (btInitCmdsStep == SET_TX_POWER)
  {
    incrementBtInitCmdsStep();
    if (rsp_system_get_tx_power.power != BT_TX_POWER)
    {
      printf("Set TX Power\r\n");
      rsp_system_get_tx_power.power = BT_TX_POWER;
      setExpectedResponse(EZS_IDX_RSP_SYSTEM_SET_TX_POWER);
      ezs_fcmd_system_set_tx_power(BT_TX_POWER, &rsp_system_get_tx_power.power_level_arrays);
      return;
    }
  }

#if USE_GET_SET_SYSTEM_SLEEP_PARAM
  if (btInitCmdsStep == GET_SYSTEM_SLEEP_PARAMETERS)
  {
    printf("Get System Sleep Parameters\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_RSP_SYSTEM_GET_SLEEP_PARAMETERS);
    ezs_cmd_system_get_sleep_parameters();
    return;
  }

  if (btInitCmdsStep == SET_SYSTEM_SLEEP_PARAMETERS)
  {
    incrementBtInitCmdsStep();
    if (memcmp(&rsp_system_get_sleep_parameters_ref.result,
            &rxPayloadPtr->rsp_system_get_sleep_parameters.result,
            sizeof(rsp_system_get_sleep_parameters_ref))
        != 0)
    {
      printf("Set System Sleep Parameters\r\n");
      setExpectedResponse(EZS_IDX_RSP_SYSTEM_SET_SLEEP_PARAMETERS);
      ezs_fcmd_system_set_sleep_parameters(rsp_system_get_sleep_parameters_ref.level
#if ENABLE_FIX_08
          ,
          rsp_system_get_sleep_parameters_ref.hid_off_sleep_time
#endif
      );
      return;
    }
  }
#endif

  if (btInitCmdsStep == GET_SMP_PRIVACY_MODE)
  {
    printf("Get SMP Privacy mode\r\n");
    incrementBtInitCmdsStep();
    setExpectedResponse(EZS_IDX_RSP_SMP_GET_PRIVACY_MODE);
    ezs_cmd_smp_get_privacy_mode();
    return;
  }

  if (btInitCmdsStep == SET_SMP_PRIVACY_MODE)
  {
    incrementBtInitCmdsStep();
    if (rxPayloadPtr->rsp_smp_get_privacy_mode.mode
        != rsp_smp_get_privacy_mode_ref.mode)
    {
      printf("Set SMP Privacy mode\r\n");
      setExpectedResponse(EZS_IDX_RSP_SMP_SET_PRIVACY_MODE);
      //Leaving the interval value unchanged from what is set in the module
      ezs_fcmd_smp_set_privacy_mode(rsp_smp_get_privacy_mode_ref.mode,
          rxPayloadPtr->rsp_smp_get_privacy_mode.interval);
      return;
    }
  }

#if USE_GET_SET_ADV_PARAM
  if (btInitCmdsStep == GET_ADVERTISING_PARAMETERS)
  {
    incrementBtInitCmdsStep();
    printf("Get Advertising Parameters\r\n");
    setExpectedResponse(EZS_IDX_RSP_GAP_GET_ADV_PARAMETERS);
    ezs_cmd_gap_get_adv_parameters();
    return;
  }

  if (btInitCmdsStep == SET_ADVERTISING_PARAMETERS)
  {
    incrementBtInitCmdsStep();

    if (memcmp(&rsp_gap_get_adv_parameters_ref.result,
            &rxPayloadPtr->rsp_gap_get_adv_parameters.result, sizeof(rsp_gap_get_adv_parameters_ref))
        != 0)
    {
      printf("Set Advertising Parameters\r\n");
      setExpectedResponse(EZS_IDX_RSP_GAP_SET_ADV_PARAMETERS);
      ezs_fcmd_gap_set_adv_parameters(rsp_gap_get_adv_parameters_ref.mode,
          rsp_gap_get_adv_parameters_ref.type, rsp_gap_get_adv_parameters_ref.channels,
          rsp_gap_get_adv_parameters_ref.high_interval,
          rsp_gap_get_adv_parameters_ref.high_duration,
          rsp_gap_get_adv_parameters_ref.low_interval,
          rsp_gap_get_adv_parameters_ref.low_duration,
          rsp_gap_get_adv_parameters_ref.flags, &rsp_gap_get_adv_parameters_ref.direct_addr,
          rsp_gap_get_adv_parameters_ref.direct_address_type);
      return;
    }
  }
#endif

  if (btInitCmdsStep == GET_CONN_PARAMETERS)
  {
    incrementBtInitCmdsStep();
    printf("Get Conn Param\r\n");
    setExpectedResponse(EZS_IDX_RSP_GAP_GET_CONN_PARAMETERS);
    ezs_cmd_gap_get_conn_parameters();
    return;
  }

  if (btInitCmdsStep == SET_CONN_PARAMETERS)
  {
    incrementBtInitCmdsStep();
    //No need to set if the current settings are correct.
    if (memcmp(&rsp_gap_get_conn_parameters_ref.result,
            &rxPayloadPtr->rsp_gap_get_conn_parameters.result,
            sizeof(rsp_gap_get_conn_parameters_ref))
        != 0)
    {
      printf("Set Conn Param\r\n");
      setExpectedResponse(EZS_IDX_RSP_GAP_SET_CONN_PARAMETERS);
      ezs_fcmd_gap_set_conn_parameters(rsp_gap_get_conn_parameters_ref.interval,
          rsp_gap_get_conn_parameters_ref.slave_latency,
          rsp_gap_get_conn_parameters_ref.supervision_timeout,
          rsp_gap_get_conn_parameters_ref.scan_interval,
          rsp_gap_get_conn_parameters_ref.scan_window,
          rsp_gap_get_conn_parameters_ref.scan_timeout);
      return;
    }
  }

  if (btInitCmdsStep == GET_SECURITY_PARAMETERS)
  {
    incrementBtInitCmdsStep();
    printf("Get Security Param\r\n");
    setExpectedResponse(EZS_IDX_RSP_SMP_GET_SECURITY_PARAMETERS);
    ezs_cmd_smp_get_security_parameters();
    return;
  }

  if (btInitCmdsStep == SET_SECURITY_PARAMETERS)
  {
    incrementBtInitCmdsStep();

    ezs_rsp_smp_get_security_parameters_t *securityParametersPtr;
    /* Stored config hasn't been read yet on first boot so default sec params
     * are used during initial boot */
    if (!shimmerStatus.booting && ShimConfig_getStoredConfig()->syncEnable)
    {
      securityParametersPtr = &rsp_smp_get_security_parameters_ref_sd_sync;
    }
    else
    {
      securityParametersPtr = &rsp_smp_get_security_parameters_ref;
    }

    if (memcmp(&securityParametersPtr->result,
            &rxPayloadPtr->rsp_smp_get_security_parameters.result,
            sizeof(rsp_smp_get_security_parameters_ref))
        != 0)
    {
      printf("Set Security Param\r\n");
      setExpectedResponse(EZS_IDX_RSP_SMP_SET_SECURITY_PARAMETERS);
      ezs_cmd_smp_set_security_parameters(securityParametersPtr->mode,
          securityParametersPtr->bonding, securityParametersPtr->keysize,
          securityParametersPtr->pairprop, securityParametersPtr->io,
          securityParametersPtr->flags);
      return;
    }
  }

  if (btInitCmdsStep == GET_PIN_CODE)
  {
    incrementBtInitCmdsStep();
    printf("Get Pin Code\r\n");
    setExpectedResponse(EZS_IDX_RSP_SMP_GET_PIN_CODE);
    ezs_cmd_smp_get_pin_code();
    return;
  }

  if (btInitCmdsStep == SET_PIN_CODE)
  {
    incrementBtInitCmdsStep();

    if (memcmp(&rxPayloadPtr->rsp_smp_get_pin_code.pin_code, &pin_code[0], sizeof(pin_code)) != 0)
    {
      printf("Set Pin Code\r\n");
      setExpectedResponse(EZS_IDX_RSP_SMP_SET_PIN_CODE);
      ezs_fcmd_smp_set_pin_code(&pin_code[0]);
      return;
    }
  }

  if (btInitCmdsStep == SET_CYSPP_PACKETIZATION)
  {
    incrementBtInitCmdsStep();
    printf("Set CYSPP packetization: immediate\r\n");
    /* The factory default is Anticipate with a 20-byte target - sized for the
     * minimum GATT MTU of 23 - so the module ships sensor data as 20-byte
     * notifications even when the client has negotiated a large MTU (Android
     * Chrome asks for 517, Windows ~527). At the 7.5 ms connection interval
     * hosts negotiate, that caps BLE throughput at roughly 5-20 KB/s, which is
     * exactly the ceiling measured on the bench.
     *
     * Immediate mode transmits whatever is buffered each time the stack can
     * take a packet. During bulk transfer the 2 Mbaud host UART outruns the
     * radio, so transmissions naturally grow to the negotiated MTU payload (up
     * to the module's 128-byte UART RX buffer per packet). Small LiteProtocol
     * responses go out at once rather than being held for an anticipation
     * window, so command latency improves too. The remaining arguments are
     * unused in this mode but must be valid: wait 1 ms, length 128, EOP 0x0D
     * (the factory default).
     *
     * This setting does NOT govern the classic-SPP transparent bridge: on
     * module FW v1.4.18.18 a Windows HCI capture (2026-09-07) showed the
     * module framing every UART byte as its own RFCOMM frame in transparent
     * mode (3716 of 3735 module->host frames = 1 byte, N1 negotiated 1011),
     * and switching this step to Anticipate/128 B/2 ms changed nothing -
     * a module-side issue raised with Ezurio. */
    setExpectedResponse(EZS_IDX_RSP_P_CYSPP_SET_PACKETIZATION);
    /* RAM scope, deliberately: this step runs unconditionally in every
     * first-boot sequence, so a flash-scoped write would burn module
     * config-flash endurance once per power-up for nothing - the module resets
     * to factory packetization on reboot and this sequence always runs again
     * before data mode can engage. */
    ezs_cmd_p_cyspp_set_packetization(0, 1, 128, 0x0D);
    return;
  }

  if (btInitCmdsStep == START_BLE_ADVERTISING_STAGE1)
  {
    incrementBtInitCmdsStep();
    if (ShimBt_isBleCurrentlyEnabled())
    {
      printf("Start BLE Advertising\r\n");
      setExpectedResponse(EZS_IDX_RSP_GAP_START_ADV);
      ezs_cmd_gap_start_adv(rsp_gap_get_adv_parameters_ref.mode,
          rsp_gap_get_adv_parameters_ref.type, rsp_gap_get_adv_parameters_ref.channels,
          rsp_gap_get_adv_parameters_ref.high_interval,
          rsp_gap_get_adv_parameters_ref.high_duration,
          rsp_gap_get_adv_parameters_ref.low_interval,
          rsp_gap_get_adv_parameters_ref.low_duration,
          rsp_gap_get_adv_parameters_ref.flags, &rsp_gap_get_adv_parameters_ref.direct_addr,
          rsp_gap_get_adv_parameters_ref.direct_address_type);
      return;
    }
    else
    {
      printf("BLE disabled - Skipping start advertising\r\n");
    }
  }

  if (btInitCmdsStep == START_BLE_ADVERTISING_STAGE2)
  {
    incrementBtInitCmdsStep();
    if (ShimBt_isBleCurrentlyEnabled())
    {
      printf("Wait for BLE start\r\n");
      setExpectedResponse(EZS_IDX_EVT_GAP_ADV_STATE_CHANGED);
      return;
    }
  }

  if (btInitCmdsStep == START_BT_ADVERTISING)
  {
    incrementBtInitCmdsStep();
    if (ShimBt_isBtClassicCurrentlyEnabled())
    {
      printf("Start BT Advertising\r\n");

      /* See BT_sbtpFlags: 07 on v1.4.17+, 03 on a module that refused bit 2,
       * 00 below v1.4.17 */
      uint8_t flags = BT_sbtpFlags();

      rsp_bt_get_parameters.discoverable = BT_DISC_MODE_GENERAL_DISCOVERABLE;
      rsp_bt_get_parameters.connectable = BT_CONN_MODE_CONNECTABLE;
      /* STORE_BT_FLAGS has normally stored the flags already. Flash scope only
       * when the stored ones still differ, so it costs one flash write per
       * change, not one per boot. The GBTP "BT params:" boot print shows
       * flags=07 once this has stuck. */
      bool toFlash = (rsp_bt_get_parameters.flags != flags);
      if (toFlash)
      {
        printf("Persisting SBTP flags %02X to module flash\r\n", flags);
      }
      BT_sendSbtp(flags, toFlash);
      return;
    }
    else
    {
      printf("BT disabled - Skipping start advertising\r\n");
    }
  }

  if (btInitCmdsStep == FR_BACKUP_BT_MAC_ID || btInitCmdsStep == FR_CHECK_BT_MAC_ID)
  {
    /* EEPROM steps - run from main context by BT_runFactoryResetEepromStep() */
    return;
  }

  if (btInitCmdsStep == FACTORY_RESET)
  {
    incrementBtInitCmdsStep();
    printf("Factory Reset\r\n");
    setExpectedResponse(EZS_IDX_EVT_SYSTEM_FACTORY_RESET_COMPLETE);
    ezs_cmd_system_factory_reset();
    return;
  }

  if (btInitCmdsStep == FR_WAIT_FOR_REBOOT_AFTER_FR)
  {
    return;
  }

  if (btInitCmdsStep == FR_UPDATE_UART)
  {
    incrementBtInitCmdsStep();
    printf("Update UART to factory default\r\n");
    //TODO resolve reference
    BtUart_update(115200, 0);
    setBtRxDmaWaitingForResponse(1);
    /* The next step, WAIT_FOR_BOOT_STAGE1, is handled earlier in this function
     * than this one, so dispatch it from the top rather than falling through */
    btInitCommands();
    return;
  }

  if (btInitCmdsStep == FR_PING)
  {
    incrementBtInitCmdsStep();
    printf("Ping\r\n");
    setExpectedResponse(EZS_IDX_RSP_SYSTEM_PING);
    ezs_cmd_system_ping();
    return;
  }

  if (btInitCmdsStep == FR_RESET_BT_MAC_ID)
  {
    incrementBtInitCmdsStep();
    printf("Reset BT Address\r\n");
    setExpectedResponse(EZS_IDX_RSP_SYSTEM_SET_BLUETOOTH_ADDRESS);

    //TODO EZ-Serial user guide states that setting to 0 will restore original
    //MAC ID but I haven't been able to get this working macaddr_t addr; memset(addr.addr,
    //0, sizeof(addr.addr)); ezs_fcmd_system_set_bluetooth_address(&addr);

    ezs_fcmd_system_set_bluetooth_address(&btMacToRestore);

    return;
  }

  if (btInitCmdsStep == FR_VERIFY_BT_MAC_ID)
  {
    incrementBtInitCmdsStep();
    printf("Read back BT address\r\n");
    setExpectedResponse(EZS_IDX_RSP_SYSTEM_GET_BLUETOOTH_ADDRESS);
    ezs_cmd_system_get_bluetooth_address();
    return;
  }

  if (btInitCmdsStep == FINISH)
  {
    if (btFactoryResetCmdsRunning)
    {
      btFactoryResetCmdsRunning = 0;
      btIsFactoryResetted = true;
    }
    else if (btAdvStartRunning)
    {
      /* DEV-1824: the module was already initialised when this list started,
       * so btIsInitialised_cb() must not run again */
      BT_endAdvStart();
      if (btAdvStartReplyMissed)
      {
        BT_retryOrFailAdvStart();
      }
      else
      {
        /* If an earlier list has failed, its reboot is still to come and has
         * to be counted */
        btAdvStartSucceeded = !btAdvStartFailed;
        btModuleRestartInAdvStart = 0;
      }
    }
    else
    {
      btInitCmdsRunning = 0;
      btIsInitialised_cb();
    }
    return;
  }
}

/* Called every 100 ms from the blink timer interrupt, for the start of BLE
 * advertising (DEV-1824) and its restart (DEV-1832). Only counts;
 * BT_serviceDeferredAdvStart() does the work. */
void BT_advStartTick(void)
{
  if (btAdvStartCountdown && (--btAdvStartCountdown == 0U))
  {
    btAdvStartDue = 1;
  }
  if (btAdvStartTimeout)
  {
    btAdvStartTimeout--;
  }
  if (shimmerStatus.btConnected)
  {
    BT_holdAdvStart(BT_ADV_RESTART_DELAY_TICKS);
  }
  else if (btAdvRestartCountdown)
  {
    btAdvRestartCountdown--;
  }
  if (btAdvStartFailed)
  {
    if (shimmerStatus.sensing || shimmerStatus.btConnected)
    {
      btAdvStartFailedTicks = BT_ADV_START_FAILED_TICKS;
    }
    else if (btAdvStartFailedTicks)
    {
      btAdvStartFailedTicks--;
    }
  }
  if (btAdvStartDue || btAdvStartRunning
      || (btAdvStateWrong && (btAdvRestartCountdown == 0U))
      || (btAdvStartFailed && (btAdvStartFailedTicks == 0U)))
  {
    /* Wake the main loop, which may be in sleep-on-exit */
    HAL_PWR_DisableSleepOnExit();
  }
}

/* A host has connected since the list started. The pin is read as well as the
 * flag, because its interrupt has to wait for the BT UART one, which is where
 * the replies step the list on. The pin means this only on the transparent data
 * path (gpio.c), and only if it was high to begin with: a module that does not
 * drive it must not keep the list from ever finishing. */
static bool BT_hasHostConnected(void)
{
  return shimmerStatus.btConnected
      || (btTransparentMode && btAdvStartPinWasHigh
          && (HAL_GPIO_ReadPin(BT_CONNECTION_GPIO_Port, BT_CONNECTION_Pin) == GPIO_PIN_RESET));
}

/* The two cases are described at BT_ADV_STATE_OFF. */
static bool BT_isAdvStateWrong(void)
{
  if (!ShimBt_isBleCurrentlyEnabled())
  {
    return (btAdvState != BT_ADV_STATE_OFF) && !shimmerStatus.sdSyncEnabled;
  }
  return (btAdvStartSteps != NULL)
      && ((btAdvState == BT_ADV_STATE_NON_CONNECTABLE_HIGH_DUTY)
          || (btAdvState == BT_ADV_STATE_NON_CONNECTABLE_LOW_DUTY));
}

/* Puts off a start or restart of advertising for at least this many ticks. */
static void BT_holdAdvStart(uint8_t ticks)
{
  if (btAdvRestartCountdown < ticks)
  {
    btAdvRestartCountdown = ticks;
  }
}

/* Stops stepping through the advertising list. Called from the BT UART
 * interrupt, or with interrupts held off. */
static void BT_endAdvStart(void)
{
  setExpectedResponse(EZS_IDX_EVT_MAX);
  btAdvStartRunning = 0;
  btAdvStartTimeout = 0;
  btInitCmdsRunning = 0;
}

/* The list did not get through. Called like BT_endAdvStart(). */
static void BT_retryOrFailAdvStart(void)
{
  if (btAdvStartAttemptsLeft)
  {
    btAdvStartIsRerun = 1;
    btAdvStartDue = 1;
  }
  else
  {
    btAdvStartFailedTicks = BT_ADV_START_FAILED_TICKS;
    btAdvStartFailed = 1;
  }
}

/* A host has connected before the list was through. The rest waits until the
 * link is down, and the run does not count as an attempt: otherwise a host that
 * keeps reconnecting could use them all up. Called like BT_endAdvStart(). */
static void BT_postponeAdvStart(void)
{
  BT_endAdvStart();
  BT_holdAdvStart(BT_ADV_RESTART_DELAY_TICKS);
  btAdvStartAttemptsLeft++;
  btAdvStartIsRerun = 1;
  btAdvStartDue = 1;
}

/* Where to start in the list. A step that an earlier run got done is left out:
 * the module reports no change of state for it, and the list would wait for one
 * until it timed out. If the start has left BLE advertising as non-connectable,
 * the restart sees to that afterwards. */
static uint8_t BT_advStartFirstStepIdx(void)
{
  if (!btAdvStartIsRerun)
  {
    return 0;
  }
  if (btAdvStartSteps == &btBootStagesStartBleAdvertising[0])
  {
    return (btAdvState != BT_ADV_STATE_OFF) ? BT_START_BLE_ADV_IDX_FINISH : 0U;
  }
  return (btAdvState == BT_ADV_STATE_OFF) ? BT_RESTART_ADV_IDX_AFTER_STOP : 0U;
}

/* Returns false once the reboots in a row have been used up. The count is kept
 * through them, and cleared when advertising has started. */
static bool BT_countAdvStartReboot(void)
{
  uint32_t reboots = RTC_getBtRebootCount();

  if (reboots >= BT_ADV_START_MAX_REBOOTS)
  {
    printf("Start advertising: still failing after %u reboots, giving up\r\n",
        (unsigned) reboots);
    return false;
  }
  RTC_setBtRebootCount(reboots + 1U);
  return true;
}

/* Every attempt missed a reply. */
static void BT_rebootAfterFailedAdvStart(void)
{
  btAdvStartFailed = 0;
  if (BT_countAdvStartReboot())
  {
    printf("Start advertising: no reply, rebooting the MCU to set the module "
           "up again\r\n");
    platform_reset();
  }
}

/* DEV-1824: starts BLE advertising once it is due. Called from the main loop,
 * which only runs once the boot sequence has finished. It does not block: the
 * module's replies step the list on, as they do at boot.
 *
 * At boot a missed reply ends in btCommWithDiffBaudRates() restarting the
 * module. Here a missed reply is skipped, which keeps a problem with BLE from
 * costing Classic as well, and the list is run again when it ends. If that does
 * not help either, the MCU reboots: a unit that never advertises cannot be
 * reached over BLE.
 *
 * Nothing is sent while a host is connected, which it can be over Classic from
 * the end of boot, or over BLE if the first run got it going but missed the
 * reply: the module takes what the MCU sends as data for the host then. The
 * rest waits until the link is down. */
void BT_serviceDeferredAdvStart(void)
{
  if (btAdvStartSucceeded)
  {
    btAdvStartSucceeded = 0;
    if (RTC_getBtRebootCount() != 0U)
    {
      RTC_setBtRebootCount(0U);
    }
  }
  if (btAdvStartFailed && (btAdvStartFailedTicks == 0U))
  {
    BT_rebootAfterFailedAdvStart();
    return;
  }

  if (btAdvStartRunning && (btAdvStartTimeout == 0U))
  {
    /* The reply can still arrive in the BT UART interrupt while this decides
     * that it has not, so claim the step with interrupts held off */
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    uint8_t replyMissed = btAdvStartRunning && (btAdvStartTimeout == 0U);
    bool hostConnected = BT_hasHostConnected();
    if (replyMissed)
    {
      setExpectedResponse(EZS_IDX_EVT_MAX);
      resetEzsPendingResponse();
      btAdvStartReplyMissed = 1;
      btAdvStartTimeout = BT_ADV_START_TIMEOUT_TICKS;
      if (hostConnected)
      {
        BT_postponeAdvStart();
      }
    }
    __set_PRIMASK(primask);
    if (replyMissed && !hostConnected)
    {
      printf("Start advertising: no reply from the module, next step\r\n");
      btInitCommands();
    }
    return;
  }

  /* DEV-1832: a start that is still owed goes first */
  if (btAdvStateWrong && (btAdvRestartCountdown == 0U) && !btAdvStartDue && !btAdvStartRunning)
  {
    printf("BLE advertising state %u is wrong, correcting it\r\n", (unsigned int) btAdvState);
    btAdvStateWrong = 0;
    btAdvStartSteps = &btBootStagesRestartBleAdvertising[0];
    btAdvStartAttemptsLeft = BT_ADV_START_ATTEMPTS;
    btAdvStartIsRerun = 0;
    btAdvStartDue = 1;
  }

  /* The countdown: a start that is owed after a link waits for the module to
   * drop what is left of the stream, as the restart does */
  if (!btAdvStartDue || (btAdvRestartCountdown != 0U)
      || !shimmerStatus.btIsInitialised || shimmerStatus.btConnected
      || btModuleStopping || btInitCmdsRunning || btFactoryResetCmdsRunning)
  {
    return;
  }

  btAdvStartDue = 0;
  btAdvStartAttemptsLeft--;
  btAdvStartReplyMissed = 0;
  setExpectedResponse(EZS_IDX_EVT_MAX);
  btAdvStartPinWasHigh
      = (HAL_GPIO_ReadPin(BT_CONNECTION_GPIO_Port, BT_CONNECTION_Pin) == GPIO_PIN_SET);
  setBtInitCmdsSteps(btAdvStartSteps);
  btInitCmdsStepIdx = BT_advStartFirstStepIdx();
  btInitCmdsStep = btAdvStartSteps[btInitCmdsStepIdx];
  btAdvStartTimeout = BT_ADV_START_TIMEOUT_TICKS;
  btAdvStartRunning = 1;
  btInitCmdsRunning = 1;
  btInitCommands();
}

uint8_t isEzsBaudRateDelayPending(void)
{
  return btInitCmdsStep == UPDATE_UART_SETTINGS_STAGE4 && btUartSettingsChanged;
}

uint8_t isEzsFactoryRebootDelayPending(void)
{
  return btInitCmdsStep == FR_WAIT_FOR_REBOOT_AFTER_FR;
}

void setBtInitCmdsSteps(uint8_t *steps)
{
  btInitCmdsSteps = steps;
}

void incrementBtInitCmdsStep(void)
{
  if (btInitCmdsStep != FINISH)
  {
    btInitCmdsStepIdx++;
    btInitCmdsStep = btInitCmdsSteps[btInitCmdsStepIdx];
  }
}

uint8_t isBtFactoryResetEepromStepPending(void)
{
  return btFactoryResetCmdsRunning
      && (btInitCmdsStep == FR_BACKUP_BT_MAC_ID || btInitCmdsStep == FR_CHECK_BT_MAC_ID);
}

/* Picks the MAC the factory reset will restore and makes sure it is in the
 * EEPROM backup before /RFAC is sent. Returns 0 if there is no MAC that can
 * be restored, in which case the module must not be reset. */
static uint8_t BT_backupMacBeforeFactoryReset(void)
{
  uint8_t *moduleMac = &rsp_system_get_bluetooth_address.address.addr[0];
  uint8_t savedMac[6];
  uint8_t savedState;

  if (ShimEeprom_readBtMacBackup(&savedMac[0], &savedState) && savedState == BT_MAC_BACKUP_FR_PENDING)
  {
    /* An earlier reset never confirmed its restore, so the module may already
     * be on its post-reset address. The saved MAC is the original - keep it. */
    printf("BT MAC: restore pending from an earlier reset, keeping saved "
           "address\r\n");
    memcpy(&btMacToRestore[0], &savedMac[0], sizeof(btMacToRestore));
    return 1;
  }

  if (!ShimEeprom_isBtMacValid(moduleMac))
  {
    printf("BT MAC: module address invalid and none saved - factory reset "
           "refused\r\n");
    return 0;
  }

  if (!ShimEeprom_writeBtMacBackup(moduleMac, BT_MAC_BACKUP_FR_PENDING))
  {
    printf("BT MAC: EEPROM backup failed - factory reset refused\r\n");
    return 0;
  }

  printf("BT MAC: saved to EEPROM\r\n");
  memcpy(&btMacToRestore[0], moduleMac, sizeof(btMacToRestore));
  return 1;
}

void BT_runFactoryResetEepromStep(void)
{
  if (btInitCmdsStep == FR_BACKUP_BT_MAC_ID)
  {
    if (!BT_backupMacBeforeFactoryReset())
    {
      /* Ends the sequence before /RFAC; btIsFactoryResetted stays false */
      btFactoryResetCmdsRunning = 0;
      return;
    }
  }
  else if (btInitCmdsStep == FR_CHECK_BT_MAC_ID)
  {
    if (memcmp(&rsp_system_get_bluetooth_address.address.addr[0],
            &btMacToRestore[0], sizeof(btMacToRestore))
        != 0)
    {
      /* Backup stays FR_PENDING, so running the reset again restores it */
      printf("BT MAC: read-back does not match saved address\r\n");
    }
    else if (!ShimEeprom_writeBtMacBackup(&btMacToRestore[0], BT_MAC_BACKUP_IDLE))
    {
      /* The module is right; only the EEPROM state is stale. A later reset
       * would keep the saved MAC, which is the same address, so no harm. */
      printf("BT MAC: restored, but EEPROM state not cleared\r\n");
      btFactoryResetMacRestored = true;
    }
    else
    {
      printf("BT MAC: restored\r\n");
      btFactoryResetMacRestored = true;
    }
  }
  else
  {
    return;
  }

  incrementBtInitCmdsStep();
  btInitCommands();
}

bool BT_isFactoryResetMacRestored(void)
{
  return btFactoryResetMacRestored;
}

/* Ends a factory reset that gave up (every baud rate timed out). Left set, the
 * flag sends the next init's FINISH down the factory-reset branch, so the
 * init callback never runs, and it keeps the unexpected-restart guard
 * disabled for the rest of the session. */
void BT_abandonFactoryReset(void)
{
  btFactoryResetCmdsRunning = 0;
}

void setBtBootModeFactoryReset(void)
{
  btFactoryResetCmdsRunning = 1;
  setBtInitCmdsSteps(&btBootStagesFactoryReset[0]);

  btIsFactoryResetted = false;
  btFactoryResetMacRestored = false;
}

void setBtBootModeFirstBoot(void)
{
  btInitCmdsRunning = 1;
  setBtInitCmdsSteps(&btBootStagesFirstBoot[0]);
}

void setBtBootModeSubsequentBoot(void)
{
  btInitCmdsRunning = 1;
  setBtInitCmdsSteps(&btBootStagesSubsequentBoot[0]);
}

void ezsHandler(ezs_packet_t *packet)
{
}

void ezsHandlerShimmer(ezs_packet_t *packet)
{
  rxPayloadPtr = &packet->payload;
  switch (packet->tbl_index)
  {
  case EZS_IDX_RSP_SYSTEM_PING:
#if ENABLE_BT_RX_DEBUG_PRINTS
    if (packet->payload.rsp_system_ping.result != EZS_ERR_SUCCESS)
    {
      printf("RX: rsp_system_ping: result=");
      printHex16(packet->payload.rsp_system_ping.result);
      printf(", runtime=");
      printHex32(packet->payload.rsp_system_ping.runtime);
      printf(", fraction=");
      printHex16(packet->payload.rsp_system_ping.fraction);
      printf("\r\n");
    }
#endif
    break;

  case EZS_IDX_RSP_SYSTEM_QUERY_FIRMWARE_VERSION:
  {
    /* Store the firmware version */
    uint8_t wasTransparent = btTransparentMode;
    rsp_system_query_firmware_version = packet->payload.rsp_system_query_firmware_version;
    BT_selectDataPath();
    if (btTransparentMode != wasTransparent)
    {
      /* The parse mode already sent at ENTER_BINARY_MODE was chosen from the
       * banner; a disagreement here means the banner parse was wrong. Loud,
       * because the data path is now inconsistent until the next boot. */
      printf("BT: WARNING boot-banner version disagreed with "
             "GET_FIRMWARE_VERSION\r\n");
    }
  }
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: rsp_system_query_firmware_version: app=");
    printHex32(packet->payload.rsp_system_query_firmware_version.app);
    printf(", stack=");
    printHex32(packet->payload.rsp_system_query_firmware_version.stack);
    printf(", protocol=");
    printHex16(packet->payload.rsp_system_query_firmware_version.protocol);
    printf(", hardware=");
    printHex8(packet->payload.rsp_system_query_firmware_version.hardware);

    /* check for protocol version older than v1.3 */
    if (packet->payload.rsp_system_query_firmware_version.protocol < 0x0103)
    {
      printf("\r\n*** PLEASE UPDATE TARGET MODULE TO LATEST VERISON OF "
             "EZ-SERIAL FIRMWARE");
    }
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_SYSTEM_REBOOT:
#if ENABLE_BT_RX_DEBUG_PRINTS
    if (packet->payload.rsp_system_reboot.result != EZS_ERR_SUCCESS)
    {
      printf("RX: rsp_system_reboot: result=");
      printHex16(packet->payload.rsp_system_reboot.result);
      printf("\r\n");
    }
#endif
    break;

  case EZS_IDX_EVT_SYSTEM_BOOT:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_system_boot: app=");
    printHex32(packet->payload.evt_system_boot.app);
    printf(", stack=");
    printHex32(packet->payload.evt_system_boot.stack);
    printf(", protocol=");
    printHex16(packet->payload.evt_system_boot.protocol);
    printf(", hardware=");
    printHex8(packet->payload.evt_system_boot.hardware);
    printf(", cause=");
    printHex8(packet->payload.evt_system_boot.cause);
    printf(", address=");
    printHexMac(packet->payload.evt_system_boot.address);
    printf("\r\n");
#endif
    /* Only reached when the module boots in binary mode. A module that boots
     * in text mode announces itself with an ASCII banner instead, which the
     * receive path watches for separately (BT_watchForBootBanner). */
    BT_handleUnexpectedModuleBoot("binary boot event");
    break;

  case EZS_IDX_EVT_GAP_ADV_STATE_CHANGED:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_gap_adv_state_changed: state=");
    printHex8(packet->payload.evt_gap_adv_state_changed.state);
    printf(", reason=");
    printHex8(packet->payload.evt_gap_adv_state_changed.reason);
    printf("\r\n");
#endif
    btAdvState = packet->payload.evt_gap_adv_state_changed.state;
    btAdvStateWrong = BT_isAdvStateWrong();
    if (btAdvStateWrong)
    {
      BT_holdAdvStart(BT_ADV_RESTART_DELAY_TICKS);
    }
    break;

  case EZS_IDX_EVT_GAP_SCAN_STATE_CHANGED:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_gap_scan_state_changed: state=");
    printHex8(packet->payload.evt_gap_scan_state_changed.state);
    printf(", reason=");
    printHex8(packet->payload.evt_gap_scan_state_changed.reason);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_EVT_GAP_CONNECTED:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_gap_connected: conn_handle=");
    printHex8(packet->payload.evt_gap_connected.conn_handle);
    printf(", address=");
    printHexMac(packet->payload.evt_gap_connected.address);
    printf(", type=");
    printHex8(packet->payload.evt_gap_connected.type);
    printf(", interval=");
    printHex16(packet->payload.evt_gap_connected.interval);
    printf(", slave_latency=");
    printHex16(packet->payload.evt_gap_connected.slave_latency);
    printf(", supervision_timeout=");
    printHex16(packet->payload.evt_gap_connected.supervision_timeout);
    printf(", bond=");
    printHex8(packet->payload.evt_gap_connected.bond);
    printf("\r\n");
#endif
    shimmerStatus.btFirstConnectionEstablished = 1;
    btBleSessionActive = 1;
    BT_setConnectionHandle(packet->payload.evt_gap_connected.conn_handle);
    setBtConnectionState(true);
    break;

  case EZS_IDX_EVT_GAP_DISCONNECTED:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_gap_disconnected: conn_handle=");
    printHex8(packet->payload.evt_gap_disconnected.conn_handle);
    printf(", reason=");
    printHex16(packet->payload.evt_gap_disconnected.reason);
    printf("\r\n");
#endif
    BT_setConnectionHandle(0xFF);
    btBleSessionActive = 0;
    /* A BLE disconnect ends any CYSPP data pipe. The in-band CYSPP status
     * event that would also say so arrives while the demux may still be in
     * raw mode, so do not rely on it alone. */
    setBtCysppState(false);
    setBtConnectionState(false);
    break;

  case EZS_IDX_EVT_P_CYSPP_STATUS:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_p_cyspp_status: status=");
    printHex8(packet->payload.evt_p_cyspp_status.status);
    printf("\r\n");
#endif
    /* Authoritative raw-pipe signal on EVERY module version: a BLE CYSPP data
     * pipe is a raw UART bridge even on SPP_SEND-framing modules, because
     * SPPM bit 1 governs classic SPP only. Host->device bytes then arrive raw
     * and MUST reach the Shimmer command parser, and device->host replies must
     * go out as raw DMA.
     *
     * Gating this to the transparent policy (bench 2026-09-07) made the state
     * permanently false on v1.4.18.18, so incoming BLE bytes went to the
     * EZ-Serial parser instead: the device never saw a command, answered
     * nothing, and every host command timed out with no TX attempt at all. */
    setBtCysppState(packet->payload.evt_p_cyspp_status.status);
    break;

  /* -------- Shimmer added start -------- */
  case EZS_IDX_RSP_SYSTEM_GET_BLUETOOTH_ADDRESS:
    /* Store the Bluetooth address */
    rsp_system_get_bluetooth_address = packet->payload.rsp_system_get_bluetooth_address;
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: rsp_system_get_bluetooth_address: Address=");
    printHexMac(packet->payload.rsp_system_get_bluetooth_address.address);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_P_CYSPP_SET_PACKETIZATION:
    if (packet->payload.rsp_p_cyspp_set_packetization.result != EZS_ERR_SUCCESS)
    {
      printf("p_cyspp_set_packetization FAILED: result=");
      printHex16(packet->payload.rsp_p_cyspp_set_packetization.result);
      printf("\r\n");
    }
    break;

  case EZS_IDX_RSP_GAP_SET_ADV_DATA:
    if (packet->payload.rsp_gap_set_adv_data.result != EZS_ERR_SUCCESS)
    {
      printf("gap_set_adv_data FAILED: result=");
      printHex16(packet->payload.rsp_gap_set_adv_data.result);
      printf("\r\n");
    }
    break;

  case EZS_IDX_RSP_GAP_SET_SR_DATA:
    if (packet->payload.rsp_gap_set_sr_data.result != EZS_ERR_SUCCESS)
    {
      printf("gap_set_sr_data FAILED: result=");
      printHex16(packet->payload.rsp_gap_set_sr_data.result);
      printf("\r\n");
    }
    break;

  case EZS_IDX_RSP_GAP_SET_DEVICE_NAME:
#if ENABLE_BT_RX_DEBUG_PRINTS
    if (packet->payload.rsp_gap_set_device_name.result != EZS_ERR_SUCCESS)
    {
      printf("RX: rsp_gap_set_device_name: Result=");
      printHex16(packet->payload.rsp_gap_set_device_name.result);
    }
#endif
    break;

  case EZS_IDX_RSP_GAP_GET_DEVICE_NAME:

    if (btNameTypeBeingRead == DEVICE_TYPE_BLE)
    {
      rsp_gap_get_device_name_ble = packet->payload.rsp_gap_get_device_name;
    }
    else
    {
      rsp_gap_get_device_name_bt = packet->payload.rsp_gap_get_device_name;
    }

#if ENABLE_BT_RX_DEBUG_PRINTS
//printf("RX: rsp_gap_get_device_name: name=");
//printHexMac(packet->payload.rsp_gap_get_device_name.name);
#endif
    break;

  case EZS_IDX_RSP_SYSTEM_GET_TX_POWER:
    rsp_system_get_tx_power = packet->payload.rsp_system_get_tx_power;
    break;

  case EZS_IDX_RSP_SYSTEM_SET_TX_POWER:
#if ENABLE_BT_RX_DEBUG_PRINTS
    if (packet->payload.rsp_system_set_tx_power.result != EZS_ERR_SUCCESS)
    {
      printf("RX: rsp_system_set_tx_power: Result=");
      printHex16(packet->payload.rsp_system_set_tx_power.result);
      printf("\r\n");
    }
#endif
    break;

  case EZS_IDX_RSP_SYSTEM_GET_UART_PARAMETERS:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: rsp_system_get_uart_parameters: Result=");
    printHex16(packet->payload.rsp_system_get_uart_parameters.result);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_GAP_GET_CONN_PARAMETERS:
#if ENABLE_BT_RX_DEBUG_PRINTS
//printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_GAP_SET_CONN_PARAMETERS:
#if ENABLE_BT_RX_DEBUG_PRINTS
    if (packet->payload.rsp_gap_set_conn_parameters.result != EZS_ERR_SUCCESS)
    {
      printf("RX: rsp_gap_set_conn_parameters: Result=");
      printHex16(packet->payload.rsp_gap_set_conn_parameters.result);
      printf("\r\n");
    }
#endif
    break;

  case EZS_IDX_RSP_SYSTEM_SET_UART_PARAMETERS:
#if ENABLE_BT_RX_DEBUG_PRINTS
    if (packet->payload.rsp_gap_set_device_appearance.result != EZS_ERR_SUCCESS)
    {
      printf("RX: rsp_gap_set_device_appearance: Result=");
      printHex16(packet->payload.rsp_gap_set_device_appearance.result);
      printf("\r\n");
    }
#endif
    break;

  case EZS_IDX_RSP_GAP_SET_DEVICE_APPEARANCE:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: rsp_gap_set_device_appearance: Result=");
    printHex16(packet->payload.rsp_gap_set_device_appearance.result);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_SMP_GET_SECURITY_PARAMETERS:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: rsp_smp_get_security_parameters: Result=");
    printHex16(packet->payload.rsp_smp_get_security_parameters.result);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_SMP_SET_SECURITY_PARAMETERS:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: rsp_smp_set_security_parameters: Result=");
    printHex16(packet->payload.rsp_smp_set_security_parameters.result);
    printf("\r\n");
#endif
    break;
  case EZS_IDX_RSP_GAP_SET_ADV_PARAMETERS:
#if ENABLE_BT_RX_DEBUG_PRINTS
    if (packet->payload.rsp_gap_set_adv_parameters.result != EZS_ERR_SUCCESS)
    {
      printf("RX: rsp_gap_set_adv_parameters: Result=");
      printHex16(packet->payload.rsp_gap_set_adv_parameters.result);
      printf("\r\n");
    }
#endif
    break;

  case EZS_IDX_RSP_GAP_GET_ADV_PARAMETERS:
#if ENABLE_BT_RX_DEBUG_PRINTS
//printHex16(packet->payload.rsp_gap_get_adv_parameters.result);
//printf("\r\n");
#endif
    break;

  case EZS_IDX_EVT_GAP_CONNECTION_UPDATED:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_gap_connection_updated: conn_handle=");
    printHex8(packet->payload.evt_gap_connection_updated.conn_handle);
    printf(", interval=");
    printHex16(packet->payload.evt_gap_connection_updated.interval);
    printf(", slave_latency=");
    printHex16(packet->payload.evt_gap_connection_updated.slave_latency);
    printf(", supervision_timeout=");
    printHex16(packet->payload.evt_gap_connection_updated.supervision_timeout);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_GAP_START_ADV:
    if (packet->payload.rsp_gap_start_adv.result != EZS_ERR_SUCCESS)
    {
      printf("gap_start_adv FAILED: result=");
      printHex16(packet->payload.rsp_gap_start_adv.result);
      printf("\r\n");
    }
    break;

  case EZS_IDX_RSP_GAP_STOP_ADV:
    if (packet->payload.rsp_gap_stop_adv.result != EZS_ERR_SUCCESS)
    {
      printf("gap_stop_adv FAILED: result=");
      printHex16(packet->payload.rsp_gap_stop_adv.result);
      printf("\r\n");
    }
    break;

  case EZS_IDX_EVT_SMP_ENCRYPTION_STATUS:
#if ENABLE_BT_RX_DEBUG_PRINTS
//printf("RX: evt_smp_encryption_status: conn_handle=");
//printHex8(packet->payload.evt_smp_encryption_status.conn_handle);
//printf(", status=");
//printHex8(packet->payload.evt_smp_encryption_status.status);
//printf("\r\n");
#endif
    break;

  case EZS_IDX_EVT_BT_CONNECTED:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_bt_connected: conn_handle=");
    printHex8(packet->payload.evt_bt_connected.conn_handle);
    printf(", Address=");
    printHexMac(packet->payload.evt_bt_connected.address);
    printf(", Type=");
    printHex8(packet->payload.evt_bt_connected.type);
    printf("\r\n");
#endif

    if (btTransparentMode)
    {
      shimmerStatus.btFirstConnectionEstablished = 1;
      /* The connected event still arrives in-band - the data bridge engages
       * after it - so use it for connect detection rather than relying on the
       * BT_CONNECTION pin, which v1.4.17.17 did not toggle (see gpio.c).
       * Disconnect detection comes from the in-band event too: the module
       * returns to command mode when the link drops and the RX demux follows
       * the CYSPP pin. */
      printf("BT connected (in-band event)\r\n");
      setBtConnectionState(true);
    }
    else
    {
      /* Non-transparent classic SPP: data arrives as SPP data events and
       * leaves as SPP_SEND commands - there is no raw bridge here, so the
       * CYSPP (data-mode) state must be false or the RX demux and
       * BtTransmit() would treat EZ-Serial frames as bridged payload.
       * Cleared explicitly rather than assumed: a preceding BLE session on
       * the same power cycle sets it, and if its teardown event were missed
       * the stale 'true' would break this classic session (a candidate for
       * the first-classic-connect-after-BLE calibration timeout seen on the
       * bench). */
      setBtCysppState(false);
      btBleSessionActive = 0;
      /* evt_bt_connected, not evt_gap_connected: this is the classic (BR/EDR)
       * event. Both payloads happen to start with a uint8_t conn_handle, so
       * the union read gave the right value, but nothing guarantees that -
       * a field added ahead of conn_handle in either struct would silently
       * hand SPP_SEND the wrong target. */
      BT_setConnectionHandle(packet->payload.evt_bt_connected.conn_handle);
      setBtConnectionState(true);
    }
    break;

  case EZS_IDX_EVT_BT_DISCONNECTED:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_bt_disconnected: conn_handle=");
    printHex8(packet->payload.evt_bt_disconnected.conn_handle);
    printf(", Reason=");
    printHex16(packet->payload.evt_bt_disconnected.reason);
    printf("\r\n");
#endif

    BT_setConnectionHandle(0xFF);
    setBtCysppState(false);
    setBtConnectionState(false);
    break;

  case EZS_IDX_EVT_SYSTEM_ERROR:
    /* Unconditional, with the code: the module reporting an internal error is
     * never debug chatter, and this event fired right before a
     * transport-switching wedge on the bench with its payload discarded. */
    printf("CYW20820 System Error: code=");
    printHex16(packet->payload.evt_system_error.error);
    printf("\r\n");

    /* A protocol error means the module discarded the in-flight command and
     * will never answer it. Without this, pending_response stays set and BT
     * TX is mute for the rest of the power cycle (bench-confirmed 2026-08-25
     * with an oversized SPP_SEND: 0x0209/0x0207 then silence). Clear it and
     * restart the data path; the boot stepper is left alone because it drives
     * its own expected-response flow. */
    if (isPendingResponseFromBtModule())
    {
      resetEzsPendingResponse();
      if (!isBtInitCmdsRunning())
      {
        /* The discarded command is most likely an SPP_SEND - retry its
         * payload from the driver's held copy first; only move on to new
         * data if there is nothing to retry. */
        if (!BtTransmitRetryLast())
        {
          ShimBt_triggerNextTransfer();
        }
      }
    }
    break;

  case EZS_IDX_RSP_SYSTEM_FACTORY_RESET:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("ACK factory reset\r\n");
#endif
    break;

  case EZS_IDX_EVT_SYSTEM_FACTORY_RESET_COMPLETE:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("Factory reset complete\r\n");
#endif
    break;

  case EZS_IDX_RSP_SYSTEM_STORE_CONFIG:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("Store config complete\r\n");
    printHex16(packet->payload.rsp_system_store_config.result);
#endif
    break;

  case EZS_IDX_RSP_SMP_GET_PRIVACY_MODE:
    break;

  case EZS_IDX_RSP_BT_CONNECT:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: idx_rsp_bt_connected: conn_handle=");
    printHex8(packet->payload.rsp_bt_connect.conn_handle);
    printf(", Result=");
    printHex16(packet->payload.rsp_bt_connect.result);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_BT_CANCEL_CONNECTION:
#if ENABLE_BT_RX_DEBUG_PRINTS
#endif
    break;
  case EZS_IDX_RSP_BT_DISCONNECT:
#if ENABLE_BT_RX_DEBUG_PRINTS
#endif
    break;

  case EZS_IDX_RSP_GAP_CONNECT:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: idx_rsp_gap_connect: conn_handle=");
    printHex8(packet->payload.rsp_gap_connect.conn_handle);
    printf(", Result=");
    printHex16(packet->payload.rsp_gap_connect.result);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_EVT_BT_CONNECTION_FAILED:
#if ENABLE_BT_RX_DEBUG_PRINTS
    BT_connectionFailed(packet->payload.evt_bt_connection_failed.conn_handle,
        packet->payload.evt_bt_connection_failed.reason);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_EVT_GATTS_DATA_WRITTEN:
    /* A GATT write surfaced to the host instead of being consumed by the CYSPP
     * pipe - in practice the client enabling the CYSPP characteristics at
     * connect time. Which attribute, and when (connect-time only vs during a
     * transfer), was the discriminating datum for the BLE investigation, so
     * the detail is kept behind the pin/GATT debug flag rather than reduced to
     * a bare "unhandled 05/02". */
#if ENABLE_BT_PIN_DEBUG_PRINTS
    printf("RX: gatts_data_written conn=");
    printHex8(packet->payload.evt_gatts_data_written.conn_handle);
    printf(" attr=");
    printHex16(packet->payload.evt_gatts_data_written.attr_handle);
    printf(" type=");
    printHex8(packet->payload.evt_gatts_data_written.type);
    printf(" len=");
    printHex16(packet->payload.evt_gatts_data_written.data.length);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_EVT_SMP_PAIRING_REQUESTED:
    printf("RX: smp_pairing_requested conn=");
    printHex8(packet->payload.evt_smp_pairing_requested.conn_handle);
    printf(" mode=");
    printHex8(packet->payload.evt_smp_pairing_requested.mode);
    printf(" bonding=");
    printHex8(packet->payload.evt_smp_pairing_requested.bonding);
    printf("\r\n");
    break;

  case EZS_IDX_EVT_SMP_PAIRING_RESULT:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_smp_pairing_result: conn_handle=");
    printHex8(packet->payload.evt_smp_pairing_result.conn_handle);
    printf(", Reason=");
    printHex16(packet->payload.evt_smp_pairing_result.result);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_SMP_GET_PIN_CODE:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: rsp_smp_get_pin_code: pin_code=");
    printf("%.*s", (int) packet->payload.rsp_smp_get_pin_code.pin_code.length,
        packet->payload.rsp_smp_get_pin_code.pin_code.data);
    printf(", Result=");
    printHex16(packet->payload.rsp_smp_get_pin_code.result);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_SMP_SET_PIN_CODE:
#if ENABLE_BT_RX_DEBUG_PRINTS
    if (packet->payload.rsp_smp_set_pin_code.result != EZS_ERR_SUCCESS)
    {
      printf("RX: rsp_smp_set_pin_code: Result=");
      printHex16(packet->payload.rsp_smp_set_pin_code.result);
      printf("\r\n");
    }
#endif
    break;

  case EZS_IDX_RSP_BT_GET_PARAMETERS:
    rsp_bt_get_parameters = packet->payload.rsp_bt_get_parameters;
    /* One line per BT init, unconditional: these values are echoed back in
     * both bt_set_parameters calls (stop- and start-advertising), so a bad
     * read here silently poisons classic discoverability. */
    printf("BT params: result=");
    printHex16(rsp_bt_get_parameters.result);
    printf(", sup_timeout=");
    printHex16(rsp_bt_get_parameters.link_super_time_out);
    printf(", disc=");
    printHex8(rsp_bt_get_parameters.discoverable);
    printf(", conn=");
    printHex8(rsp_bt_get_parameters.connectable);
    printf(", flags=");
    printHex8(rsp_bt_get_parameters.flags);
    printf(", scn=");
    printHex8(rsp_bt_get_parameters.scn);
    printf(", act_disc=");
    printHex16(rsp_bt_get_parameters.active_bt_discoverability);
    printf(", act_conn=");
    printHex16(rsp_bt_get_parameters.active_bt_connectability);
    printf("\r\n");
    break;

  case EZS_IDX_RSP_BT_SET_PARAMETERS:
    /* Unconditional: the boot stepper advances on any matching response, so a
     * rejected bt_set_parameters (e.g. a layout change in a new module FW)
     * silently leaves the device non-discoverable/non-connectable after the
     * stop-advertising step. */
    if (packet->payload.rsp_bt_set_parameters.result != EZS_ERR_SUCCESS)
    {
      printf("bt_set_parameters FAILED: result=");
      printHex16(packet->payload.rsp_bt_set_parameters.result);
      printf(", flags=%02X\r\n", btSbtpFlagsSent);
      if ((btSbtpFlagsSent & BT_SBTP_FLAG_NO_SPP_HOLD) && !btSbtpNoHoldRefused && btInitCmdsRunning)
      {
        /* A module without SBTP bit 2 refuses the whole command (020C on
         * v1.4.16.16, the v1.4.18.18 release and test_254), so send it again
         * without */
        printf("SBTP flag 04 refused, resending without it\r\n");
        btSbtpNoHoldRefused = true;
        BT_repeatLastInitStep();
      }
    }
    else if (btSbtpSentToFlash)
    {
      /* What the next GBTP would read back */
      rsp_bt_get_parameters.flags = btSbtpFlagsSent;
    }
    break;

  case EZS_IDX_RSP_BT_GET_DEVICE_CLASS:
    /* Response is ignored */
    break;

  case EZS_IDX_RSP_BT_SET_DEVICE_CLASS:
#if ENABLE_BT_RX_DEBUG_PRINTS
    if (packet->payload.rsp_bt_set_device_class.result != EZS_ERR_SUCCESS)
    {
      printf("RX: rsp_bt_set_device_class: Result=");
      printHex16(packet->payload.rsp_bt_set_device_class.result);
      printf("\r\n");
    }
#endif
    break;

  case EZS_IDX_RSP_SYSTEM_GET_SLEEP_PARAMETERS:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: rsp_system_get_sleep_parameters: level=");
    printHex8(packet->payload.rsp_system_get_sleep_parameters.level);
#if ENABLE_FIX_08
    printf(", hid_off_sleep_time=");
    printHex16(packet->payload.rsp_system_get_sleep_parameters.hid_off_sleep_time);
#endif
    printf("\r\n");
#endif
    break;

  /* EZS_IDX_RSP_PROTOCOL_SET_PARSE_MODE is #defined to the same index, and
   * what arrives here is the RESPONSE - payload is ezs_rsp_..._t (a result
   * code), not the command's mode byte. Reading .mode showed the low half of
   * the result and hid failures. Reported unconditionally: this step is what
   * puts an SPP_SEND-framing module into binary/non-transparent mode, so a
   * failure here invalidates the whole classic-SPP data path. */
  case EZS_IDX_RSP_SYSTEM_SET_BLUETOOTH_ADDRESS:
    /* A rejected restore also shows as a read-back mismatch at
     * FR_CHECK_BT_MAC_ID; this says why */
    if (packet->payload.rsp_system_set_bluetooth_address.result != EZS_ERR_SUCCESS)
    {
      printf("system_set_bluetooth_address FAILED: result=");
      printHex16(packet->payload.rsp_system_set_bluetooth_address.result);
      printf("\r\n");
    }
    break;

  case EZS_IDX_RSP_PROTOCOL_SET_PARSE_MODE:
    if (packet->payload.rsp_protocol_set_parse_mode.result != EZS_ERR_SUCCESS)
    {
      printf("protocol_set_parse_mode FAILED: result=");
      printHex16(packet->payload.rsp_protocol_set_parse_mode.result);
      printf("\r\n");
    }
    break;

  case EZS_IDX_CMD_PROTOCOL_GET_PARSE_MODE:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: cmd_protocol_get_parse_mode: mode=");
    printHex8(packet->payload.rsp_protocol_get_parse_mode.mode);
    printf("\r\n");
#endif
    break;

  case EZS_IDX_RSP_SYSTEM_SET_SLEEP_PARAMETERS:
    if (packet->payload.rsp_system_set_sleep_parameters.result != EZS_ERR_SUCCESS)
    {
      printf("set_sleep_parameters FAILED: result=");
      printHex16(packet->payload.rsp_system_set_sleep_parameters.result);
      printf("\r\n");
    }
    break;

  case EZS_IDX_EVT_SPP_DATA_RECEIVED:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: evt_spp_data_received: conn_handle=");
    printHex8(packet->payload.evt_spp_data_received.conn_handle);
    printf(", length=%d", packet->payload.evt_spp_data_received.data.length);
    printf(", data=[");
    for (uint16_t i = 0; i < packet->payload.evt_spp_data_received.data.length; i++)
    {
      printHex8(packet->payload.evt_spp_data_received.data.data[i]);
      if (i < packet->payload.evt_spp_data_received.data.length - 1)
      {
        printf(" ");
      }
    }
    printf("]\r\n");
#endif
    BT_setConnectionHandle(packet->payload.evt_spp_data_received.conn_handle);

    uint16_t count = 1;
    uint16_t i = 0;
    while (i < packet->payload.evt_spp_data_received.data.length)
    {
      count = getDmaWaitingForResponse();
      ShimBt_dmaConversionDone(&packet->payload.evt_spp_data_received.data.data[i]);
      /* Never advance by zero - see the matching guard in
       * btUartDmaRxCpltCallback(). A 0 expected-byte count would spin here
       * forever in the EZ-Serial event handler, which runs from the UART RX
       * interrupt. */
      i += (count > 0U) ? count : 1U;
    }
    break;

  case EZS_IDX_RSP_SPP_SEND_COMMAND:
    if (packet->payload.rsp_spp_send_command.result != EZS_ERR_SUCCESS)
    {
      /* Retry the same payload from the driver's held copy - the retry round
       * trip itself paces us to the radio's drain rate, and nothing is lost.
       *
       * 0x0109 (insufficient resources) is the module's SPP queue toward the
       * radio being full: normal flow control on any saturated transfer, and
       * every occurrence recovers on the first retry, so it is logged only
       * under the RX debug flag. Anything else means the module refused the
       * send for a reason worth seeing (e.g. 0x0502 CONNECTION_REQUIRED when
       * no data channel is up yet), so it prints rate-limited. */
      sppSendFailStreak++;
      if (packet->payload.rsp_spp_send_command.result != EZS_ERR_CORE_INSUFFICIENT_RESOURCES)
      {
        if (sppSendFailStreak == 1U || (sppSendFailStreak % 100U) == 0U)
        {
          printf("spp_send rejected (streak=%u): result=", sppSendFailStreak);
          printHex16(packet->payload.rsp_spp_send_command.result);
          printf("\r\n");
        }
      }
#if ENABLE_BT_RX_DEBUG_PRINTS
      else if (sppSendFailStreak == 1U || (sppSendFailStreak % 100U) == 0U)
      {
        printf("spp_send backpressure (streak=%u)\r\n", sppSendFailStreak);
      }
#endif
      if (BtTransmitRetryLast())
      {
        /* Retry in flight: the pending response serializes everything else,
         * so do not start the next transfer on top of it. */
        break;
      }
      /* Retry budget exhausted (chunk dropped) - fall through so the stream
       * keeps moving rather than going mute. */
    }
    else
    {
      sppSendFailStreak = 0;
      BtTransmitAckLast();
    }
    ShimBt_triggerNextTransfer();
    break;

    /* -------- Shimmer added end -------- */

  default:
#if ENABLE_BT_RX_DEBUG_PRINTS
    printf("RX: unhandled packet: ");
    printHex8(packet->header.group);
    printf("/");
    printHex8(packet->header.id);
    printf("\r\n");
#endif
    break;
  }

  //printf("\r\n");

  if (packet->tbl_index == expectedResponseIdx)
  {
    progressToNextBtInCmd();
  }
}

void progressToNextBtInCmd(void)
{
  if (btInitCmdsRunning || btFactoryResetCmdsRunning)
  {
    /* A host that connects while the advertising list is running must not be
     * sent its commands */
    if (btAdvStartRunning && (btInitCmdsStep != FINISH) && BT_hasHostConnected())
    {
      BT_postponeAdvStart();
      return;
    }
    /* Set the expected response to be invalid */
    setExpectedResponse(EZS_IDX_EVT_MAX);
    /* Continue with the next stage */
    btInitCommands();
  }
}

void setExpectedResponse(uint16_t idx)
{
  expectedResponseIdx = idx;
}

bool isBtIsFactoryResetted(void)
{
  return btIsFactoryResetted;
}

bool isBtInitCmdsRunning(void)
{
  return btInitCmdsRunning;
}

bool isBtFactoryResetCmdsRunning(void)
{
  return btFactoryResetCmdsRunning;
}

void setBtCysppState(bool state)
{
  btCysppState = state;
  //TODO move out of this driver file
  //HAL_GPIO_WritePin(LED_RED_GPIO_Port, LED_RED_Pin, btCysppState? GPIO_PIN_SET:GPIO_PIN_RESET);

  //TODO move out of this driver file and make common with implementation in shimmer_bt_comms.c
  if (!state && ShimBt_getDataRateTestState())
  {
    ShimBt_setDataRateTestState(0);
    ShimBt_clearBtTxBuf(1);
  }
}

bool getBtCysppState(void)
{
  return btCysppState;
}

/* The raw data pipe is engaged at this instant: the cached state says so AND
 * the module's CYSPP pin is still LOW. For the RX demux, which must not trust
 * the cached state alone.
 *
 * The pin goes HIGH the moment the module leaves data mode - for good at a BLE
 * disconnect - and the module then sends its EZ-Serial events
 * (gap_disconnected, adv_state_changed). The cached state is cleared only by
 * the pin's EXTI handler, and the BT UART RX interrupt can preempt that, so the
 * demux saw a stale 'true' and fed those event bytes to the Shimmer command
 * parser, which executed whatever they happened to spell. Bench capture,
 * 2026-10-02 (diagnostic build): the EXTI handler's own print was cut in half
 * by the parser's input bytes, and SET_WR_ACCEL_RANGE ran, sent by nobody.
 * Separately, Shimmer Capture Web left a sensor streaming after its BLE link
 * closed with no START_STREAMING from the host; this race is the likely cause,
 * but that case was not reproduced.
 * Reading the pin closes the window. The cached state still gates it, because
 * the pin alone does not say whether a data pipe was ever opened. */
bool BT_isRawPipeEngagedNow(void)
{
  return btCysppState
      && (HAL_GPIO_ReadPin(BT_CYSPP_GPIO_Port, BT_CYSPP_Pin) == GPIO_PIN_RESET);
}

uint8_t *BT_getCyw20820MacAddressPtr(void)
{
  return &rsp_system_get_bluetooth_address.address.addr[0];
}

/* GET_BT_VERSION_STR (0xA1), and the dock's equivalent, reply with this
 * string from log-and-stream-common's btVerStrResponse[100]. Hosts take 99
 * bytes as the longest reply (shimmer-web-sdk's stream framing rejects a longer
 * 0xA2 response), so the string stays within 100 bytes with its terminator. */
#define BT_VER_STR_SIZE 100U

void BT_generateCyw20820FirmwareVersionStr(char *str)
{
  static const char buildPrefix[] = ", build=";
  int len = snprintf(str, BT_VER_STR_SIZE, "CYW20820 app=v%02d.%02d.%02d.%02d, stack=0x%08x, protocol=0x%04x, hardware=0x%02x",
      (uint8_t) (rsp_system_query_firmware_version.app >> 24),
      (uint8_t) (rsp_system_query_firmware_version.app >> 16),
      (uint8_t) (rsp_system_query_firmware_version.app >> 8),
      (uint8_t) (rsp_system_query_firmware_version.app >> 0),
      (uint16_t) rsp_system_query_firmware_version.stack,
      rsp_system_query_firmware_version.protocol,
      rsp_system_query_firmware_version.hardware);
  /* An Infineon test build's name (DEV-1510), e.g. ", build=test_251". It goes
   * last so a host matching the fields above is unaffected, and a public
   * release adds nothing. The base string is 75 characters, so a name of up
   * to BT_BUILD_TAG_MAX_LEN always fits; the check guards the buffer anyway. */
  if (btModuleBuildTag[0] != '\0' && len > 0
      && (size_t) len + (sizeof(buildPrefix) - 1U) + strlen(btModuleBuildTag) < BT_VER_STR_SIZE)
  {
    strcat(str, buildPrefix);
    strcat(str, btModuleBuildTag);
  }
}

uint8_t BT_isFirmwareVersionAtLeast(uint8_t major, uint8_t minor, uint8_t patch)
{
  uint8_t fw_major = (uint8_t) (rsp_system_query_firmware_version.app >> 24);
  uint8_t fw_minor = (uint8_t) (rsp_system_query_firmware_version.app >> 16);
  uint8_t fw_patch = (uint8_t) (rsp_system_query_firmware_version.app >> 8);
  /* The 4th component (build, bits 7:0) is not part of the comparison: every
   * module release we gate on differs by major/minor/patch. */

  if (fw_major > major)
  {
    return 1;
  }
  else if (fw_major == major)
  {
    if (fw_minor > minor)
    {
      return 1;
    }
    else if (fw_minor == minor)
    {
      if (fw_patch >= patch)
      {
        return 1;
      }
    }
  }
  return 0;
}

//TODO placeholder for now, implement this later
uint8_t BT_connect(uint8_t *addr)
{
  ezs_cmd_bt_connect_t bt_conn;
  uint8_t addrReverse[6];

  /*//TODO how to distinguish between Master and slave
   if(bt_conn.type == MASTER)
   {
   memcpy(bt_conn.address.addr, addr, 6); //copying the MAC address
   }
   else if (bt_conn.type == SLAVE)
   {
   memset(bt_conn.address.addr, addr, 6);
   }*/

  addrReverse[0] = addr[5];
  addrReverse[1] = addr[4];
  addrReverse[2] = addr[3];
  addrReverse[3] = addr[2];
  addrReverse[4] = addr[1];
  addrReverse[5] = addr[0];

  memcpy(bt_conn.address.addr, addrReverse, 6);
  bt_conn.type = 1; //for SPP
  printf("Connecting to MAC: %02X:%02X:%02X:%02X:%02X:%02X\n", addr[0], addr[1],
      addr[2], addr[3], addr[4], addr[5]);
  //connect

  //1 for SPP, other params are set to 0 as they are not implemented in the CYW20820 EZ-Serial firmware
  //ezs_cmd_gap_connect(&bt_conn.address.addr, 0, 0, 0, 0, 0, 0, CONNECTION_TIMEOUT_S);

  //setExpectedResponse(EZS_IDX_CMD_BT_CONNECT);

  uint8_t status = ezs_cmd_bt_connect(&bt_conn.address.addr, 1); //1 for SPP
  printf("Connection Status Code: %02X\n", status);

  /* Connection status codes :
 0x00 -> Success
 0x01 -> Failure
 0x02 -> Timeout
 0x03 -> Already connected
 else other error*/

  //while (1)
  //{
  //  if (status == 0) //Success case
  //  {
  //    printf("Connection success\n");
  //    active_conn_handle = 0;
  //    return active_conn_handle;
  //  }
  //  else if ((((clock() - start_time) * 1000 / CLOCKS_PER_SEC) > 5000))
  //  {
  //    printf("Connection failed\n");
  //    BT_connectionFailed(0xFF, 0x0008);
  //    active_conn_handle = 0xFF;
  //    return 0;
  //  }
  //  else
  //  {
  //    printf("Connection Status Code: %02X\n", status);
  //    return 0;
  //  }
  //}
  return active_conn_handle; //Feels unnecessary
}

uint8_t BT_disconnect(void)
{
  ezs_cmd_bt_disconnect_t bt_disc;
  bt_disc.conn_handle = active_conn_handle; //this detects an active connection
  if (bt_disc.conn_handle == 0xFF)
  {
    printf("No active connection detected\n");
  }
  else
  {
    setExpectedResponse(EZS_IDX_CMD_BT_DISCONNECT);
    ezs_cmd_bt_disconnect(bt_disc.conn_handle);
  }
  return 0;
}

void BT_cancelConnection(void)
{
  //expects a response of 11 bytes
  uint8_t response[11];
  setExpectedResponse(EZS_IDX_CMD_BT_CANCEL_CONNECTION);
  ezs_cmd_bt_cancel_connection();
  printf("Received response from BT cancel connection:\n");
  for (int i = 0; i < 11; i++)
  {
    printf("0x%02X ", response[i]);
  }
  printf("\n");
}

//TODO fix this
void BT_connectionFailed(uint8_t conn_handle, uint16_t reason)
{
  printf("Connection Failed! Conn Handle: %02X, Reason: %04X\n", conn_handle, reason);

  //Handling failure cases
  switch (reason)
  {
  case 0x0001:
    printf("Reason: Authentication Failed\n");
    break;
  case 0x0008:
    printf("Reason: Connection Timeout\n");
    break;
  case 0x0013:
    printf("Reason: Remote Device Terminated Connection\n");
    break;
  default:
    printf("Reason: Unknown Error\n");
    break;
  }
}

void BT_startDone_cb(void (*callback)(void))
{
  btIsInitialised_cb = callback;
}

void BT_setConnectionHandle(uint8_t conn_handle)
{
  active_conn_handle = conn_handle;
}

uint8_t BT_getConnectionHandle(void)
{
  return active_conn_handle;
}
