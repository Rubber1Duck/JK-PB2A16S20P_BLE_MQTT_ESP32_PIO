#include "parser.h"
#include <cmath>
#include <cstring>
#include <type_traits>
#include <random>

uint32_t lastPublishTimeCellData = 0;
uint32_t lastDataReceivedTime = 0;
bool first_run = true;
const uint8_t pos_of_Counter = 5; // position of FrameCounter in the message

// Timestamp (epoch milliseconds) of the currently processed frame, captured in notifyCB right after the full message was received (CRC OK)
static int64_t currentRecordTimestamp = 0;

// variables for charge/discharge / day calculation
float_t Q_charged = 0;    // charge in As
float_t Q_discharged = 0; // discharge in As
float_t Q_charged_mAh = 0;
float_t Q_discharged_mAh = 0;

float_t Q_charged_mAh_old = 0;
float_t Q_discharged_mAh_old = 0;
char Q_charged_mAh_str[32];
char Q_discharged_mAh_str[32];

float_t Q_heating = 0; // heating in As
float_t Q_heating_mAh = 0; // heating in mAh
float_t Q_heating_mAh_old = 0; // heating in mAh (old value)
float_t heating_power = 0; // heating power in W
float_t heating_power_old = 0; // heating power in W (old value)
char heating_power_str[32]; // heating power as string
char Q_heating_mAh_str[32]; // heating mAh as string

uint32_t battery_power_calculated = 0;

uint8_t counter_last = 0;

//std::random_device rd;  
//std::mt19937 gen(rd());
//std::uniform_int_distribution<int> distrib(0, 7000);

constexpr uint32_t PARSER_PERF_LOG_INTERVAL_MS = 60000;
uint32_t parserPerfLastLogMs = 0;
uint32_t parserPerfFrameCount = 0;
uint32_t parserPerfHeapBeforeMin = UINT32_MAX;
uint32_t parserPerfHeapAfterMin = UINT32_MAX;
int32_t parserPerfHeapDeltaMax = 0;
int64_t parserPerfHeapDeltaSum = 0;

struct CellTopicCache
{
    bool valid;
    char devicename[MQTT_DEVICENAME_LEN + 1];
    char base_data[MQTT_TOPIC_BUFFER_SIZE];
    char base_debug[MQTT_TOPIC_BUFFER_SIZE];
    char base_device[MQTT_TOPIC_BUFFER_SIZE];
    char base_config[MQTT_TOPIC_BUFFER_SIZE];
    char cell_voltage[32][MQTT_TOPIC_BUFFER_SIZE];
    char cell_wire_res[32][MQTT_TOPIC_BUFFER_SIZE];
    char cell_config_wire_res[32][MQTT_TOPIC_BUFFER_SIZE];
};

CellTopicCache cellTopicCache = {};

char uart_protocol_number_str[][63]= {
    "4G-GPS Remote module Common protocol V4.2",
    "JK BMS RS485 Modbus V1.0",
    "NIU U SERIES",
    "China tower shared battery cabinet V1.1",
    "PACE_RS485_Modbus_V1.3",
    "PYLON_low_voltage_Protocol_RS485_V3.5",
    "Growatt_BMS_RS485_Protocol_1xSxxP_ESS_Rev2.01",
    "Voltronic_Inverter_and_BMS_485_communication_protocol_20200325",
    "China tower shared battery cabinet V2.0",
    "WOW_RS485_Modbus_V1.3",
    "JK BMS LCD Protocol V2.0",
    "UART1 User customization",
    "UART2 User customization",
    "(9600) JK BMS RS485 Modbus V1.0",
    "(9600) PYLON_low_voltage_Protocol_RS485_V3.5",
    "JK BMS PBxx SERIES LCD Protocol V1.0",
    "JK BMS LIN BUS V1.0",
    "RS485 Protocol 17",
    "RS485 Protocol 18",
    "RS485 Protocol 19",
    "RS485 Protocol 20"
};

char can_protocol_number_str[][65]= {
    "JK BMS CAN Protocol (250K) V2.0",
    "Deye Low-voltage hybrid inverter CAN communication protocol V1.0",
    "PYLON-Low-voltage-V1.2",
    "Growatt BMS CAN-Bus-protocol-low-voltage_Rev_05",
    "Victron_CANbus_BMS_protocol_20170717",
    "MEGAREVO_Hybird_BMSCAN_Protocol_V1.0",
    "JK BMS CAN Protocol (500K) V2.0",
    "INVT BMS CAN Bus protocol V1.02",
    "GoodWe LV BMS Protocol (EX/EM/S-BP/BP)",
    "FSS-ConnectingBat-TI-en-10 Version 1.0",
    "MUST PV1800F-CAN communication Protocol1.04.04",
    "LuxpowerTek Battery CAN protocol V01",
    "CAN BUS User customization 1",
    "CAN BUS User customization 2",
    "CAN BUS Protocol 014",
    "CAN BUS Protocol 015",
    "CAN BUS Protocol 016",
    "CAN BUS Protocol 017",
    "CAN BUS Protocol 018",
    "CAN BUS Protocol 019",
    "CAN BUS Protocol 020"
};

char Trigger_values_str[][27] = {
    "OFF",
    "Low SOC",
    "Battery Over Voltage",
    "Battery Under Voltage",
    "Battery Cell Over Voltage",
    "Battery Cell Under Voltage",
    "Charge Over Current",
    "Discharge Over Current",
    "Battery Over Temperature",
    "MOSFET Over Temperature",
    "System Alarm",
    "Battery Low Temperature",
    "Remote Control",
    "Above SOC",
    "MOSFET Abnormal"
};


struct PublishTimeSlot
{
    uint32_t hash;
    uint32_t lastPublishTime;
    bool used;
};

constexpr size_t PUBLISH_TIME_SLOT_COUNT = 128;
PublishTimeSlot publishTimeSlots[PUBLISH_TIME_SLOT_COUNT] = {};

static uint32_t hashTopic(const char *topic)
{
    // FNV-1a 32-bit hash for deterministic, allocation-free lookup.
    uint32_t hash = 2166136261u;
    while (*topic != '\0')
    {
        hash ^= static_cast<uint8_t>(*topic++);
        hash *= 16777619u;
    }
    return hash;
}

static PublishTimeSlot &resolvePublishTimeSlot(const char *topic)
{
    const uint32_t hash = hashTopic(topic);
    const size_t start = hash % PUBLISH_TIME_SLOT_COUNT;

    for (size_t i = 0; i < PUBLISH_TIME_SLOT_COUNT; ++i)
    {
        const size_t idx = (start + i) % PUBLISH_TIME_SLOT_COUNT;
        if (!publishTimeSlots[idx].used || publishTimeSlots[idx].hash == hash)
        {
            publishTimeSlots[idx].used = true;
            publishTimeSlots[idx].hash = hash;
            return publishTimeSlots[idx];
        }
    }

    // Fallback: overwrite deterministic slot if table is saturated.
    publishTimeSlots[start].used = true;
    publishTimeSlots[start].hash = hash;
    return publishTimeSlots[start];
}

// Wraps numeric values as JSON numbers and other values as escaped JSON strings.
static void buildJsonValuePayload(char *out, size_t outSize, const char *value)
{
    char *end = nullptr;
    const double parsedValue = value == nullptr ? 0.0 : strtod(value, &end);
    const bool isNumber = value != nullptr && value[0] != '\0' && end != value && *end == '\0' && std::isfinite(parsedValue);
    if (isNumber)
    {
        snprintf(out, outSize, "{\"time\":%lld,\"value\":%s}", static_cast<long long>(currentRecordTimestamp), value);
        return;
    }

    char escaped[96];
    size_t j = 0;
    for (size_t i = 0; value != nullptr && value[i] != '\0' && j < sizeof(escaped) - 2; ++i)
    {
        char c = value[i];
        if (c == '"' || c == '\\')
        {
            escaped[j++] = '\\';
        }
        escaped[j++] = c;
    }
    escaped[j] = '\0';
    snprintf(out, outSize, "{\"time\":%lld,\"value\":\"%s\"}", static_cast<long long>(currentRecordTimestamp), escaped);
}

template <typename T>
void publishIfChanged(T &currentValue, T newValue, const char *publishValue, const char *topic)
{
    if (topic == nullptr || publishValue == nullptr)
    {
        return;
    }

    uint32_t currentTime = millis();
    PublishTimeSlot &slot = resolvePublishTimeSlot(topic);
    uint32_t lastPublishTimeTopic = slot.lastPublishTime;

    // Check if the value has changed or MIN_PUB_TIME is greater than 0 and the time has passed since the last publish
    if (currentValue != newValue || (min_pub_time > 0 && (currentTime - lastPublishTimeTopic) >= (static_cast<uint32_t>(min_pub_time) * 1000UL)))
    {
        char jsonPayload[MQTT_PAYLOAD_BUFFER_SIZE];
        buildJsonValuePayload(jsonPayload, sizeof(jsonPayload), publishValue);
        // Only advance change tracking when the message was really enqueued.
        if (toMqttQueue(topic, jsonPayload))
        {
            currentValue = newValue;
            slot.lastPublishTime = currentTime; // Update the last publish time for the topic
        }
    }
}

template <typename T>
void publishIfChangedWithSuffix(T &currentValue, T newValue, const char *publishValue, const char *baseTopic, const char *suffix)
{
    char topic[MQTT_TOPIC_BUFFER_SIZE];
    snprintf(topic, sizeof(topic), "%s%s", baseTopic, suffix);
    publishIfChanged(currentValue, newValue, publishValue, topic);
}

static void toMqttQueueWithSuffix(const char *baseTopic, const char *suffix, const char *payload, bool retain = false)
{
    char topic[MQTT_TOPIC_BUFFER_SIZE];
    snprintf(topic, sizeof(topic), "%s%s", baseTopic, suffix);
    char jsonPayload[MQTT_PAYLOAD_BUFFER_SIZE];
    buildJsonValuePayload(jsonPayload, sizeof(jsonPayload), payload);
    toMqttQueue(topic, jsonPayload, retain);
}

static void toMqttQueueWithSuffix(const char *baseTopic, const char *suffix, const String &payload, bool retain = false)
{
    char topic[MQTT_TOPIC_BUFFER_SIZE];
    snprintf(topic, sizeof(topic), "%s%s", baseTopic, suffix);
    char jsonPayload[MQTT_PAYLOAD_BUFFER_SIZE];
    buildJsonValuePayload(jsonPayload, sizeof(jsonPayload), payload.c_str());
    toMqttQueue(topic, jsonPayload, retain);
}

template <typename T>
static typename std::enable_if<std::is_integral<T>::value && std::is_unsigned<T>::value, void>::type
toMqttQueueWithSuffixNumber(const char *baseTopic, const char *suffix, T payload, bool retain = false)
{
    char payload_buffer[24];
    snprintf(payload_buffer, sizeof(payload_buffer), "%lu", static_cast<unsigned long>(payload));
    toMqttQueueWithSuffix(baseTopic, suffix, payload_buffer, retain);
}

template <typename T>
static typename std::enable_if<std::is_integral<T>::value && std::is_signed<T>::value, void>::type
toMqttQueueWithSuffixNumber(const char *baseTopic, const char *suffix, T payload, bool retain = false)
{
    char payload_buffer[24];
    snprintf(payload_buffer, sizeof(payload_buffer), "%ld", static_cast<long>(payload));
    toMqttQueueWithSuffix(baseTopic, suffix, payload_buffer, retain);
}

static void toMqttQueueWithSuffixFloat(const char *baseTopic, const char *suffix, float payload, uint8_t precision, bool retain = false)
{
    char payload_buffer[32];
    dtostrf(payload, 0, precision, payload_buffer);
    toMqttQueueWithSuffix(baseTopic, suffix, payload_buffer, retain);
}

static void rebuildCellTopicCache(const char *devicename)
{
    memset(&cellTopicCache, 0, sizeof(cellTopicCache));
    cellTopicCache.valid = true;
    strncpy(cellTopicCache.devicename, devicename, sizeof(cellTopicCache.devicename) - 1);

    snprintf(cellTopicCache.base_data, sizeof(cellTopicCache.base_data), "%s%s/data/", mqtt_main_topic.c_str(), cellTopicCache.devicename);
    snprintf(cellTopicCache.base_debug, sizeof(cellTopicCache.base_debug), "%s%s/debug/", mqtt_main_topic.c_str(), cellTopicCache.devicename);
    snprintf(cellTopicCache.base_device, sizeof(cellTopicCache.base_device), "%s%s/device/", mqtt_main_topic.c_str(), cellTopicCache.devicename);
    snprintf(cellTopicCache.base_config, sizeof(cellTopicCache.base_config), "%s%s/config/", mqtt_main_topic.c_str(), cellTopicCache.devicename);

    for (uint8_t i = 0; i < 32; ++i)
    {
        snprintf(cellTopicCache.cell_voltage[i], sizeof(cellTopicCache.cell_voltage[i]), "%scells/voltage/cell_v_%02d", cellTopicCache.base_data, i + 1);
        snprintf(cellTopicCache.cell_wire_res[i], sizeof(cellTopicCache.cell_wire_res[i]), "%scells/wire_res/cell_wr_%02d", cellTopicCache.base_data, i + 1);
        snprintf(cellTopicCache.cell_config_wire_res[i], sizeof(cellTopicCache.cell_config_wire_res[i]), "%scells/cell_cwr_%02d", cellTopicCache.base_config, i + 1);
    }
}

static void ensureCellTopicCache(const char *devicename)
{
    if (!cellTopicCache.valid || strncmp(cellTopicCache.devicename, devicename, sizeof(cellTopicCache.devicename) - 1) != 0)
    {
        rebuildCellTopicCache(devicename);
    }
}

template <typename T>
void publishIfChanged(T &currentValue, T newValue, const char *publishValue, const String &topic)
{
    publishIfChanged(currentValue, newValue, publishValue, topic.c_str());
}
String getLocalTimeString()
{
    struct tm timeinfo;
    if (!getLocalTime(&timeinfo))
    {
        return "[NO TIME]";
    }
    char timeBuffer[32];
    strftime(timeBuffer, sizeof(timeBuffer), "%Y-%m-%dT%H:%M:%S", &timeinfo);
    return String(timeBuffer);
}

int64_t currentEpochMillis()
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<int64_t>(tv.tv_sec) * 1000LL + tv.tv_usec / 1000;
}

DeviceInfo deviceinfo;
bool has_device_info = false;

void readDeviceInfoRecord(void *message, const char *devicename, int64_t timestamp)
{
    // Startzeit für die Verarbeitung des Datensatzes
    // uint32_t start_time = millis();
    currentRecordTimestamp = timestamp;
    memcpy(&deviceinfo, message, message_length); // Kopiere 300 Bytes in die Struktur
    has_device_info = true;

    // Ensure fixed-size text fields are null-terminated before downstream use.
    deviceinfo.ManufacturerDeviceID[sizeof(deviceinfo.ManufacturerDeviceID) - 1] = '\0';
    deviceinfo.HardwareVersion[sizeof(deviceinfo.HardwareVersion) - 1] = '\0';
    deviceinfo.SoftwareVersion[sizeof(deviceinfo.SoftwareVersion) - 1] = '\0';
    deviceinfo.DeviceName[sizeof(deviceinfo.DeviceName) - 1] = '\0';
    deviceinfo.HardwareOptions[sizeof(deviceinfo.HardwareOptions) - 1] = '\0';

    ensureCellTopicCache(devicename);
    const char *base_device = cellTopicCache.base_device;

    // Publish the FrameCounter to MQTT
    toMqttQueueWithSuffixNumber(base_device, "read_count", deviceinfo.FrameCounter);

    // Publish Manufacturer Device ID
    toMqttQueueWithSuffix(base_device, "vendor_id", deviceinfo.ManufacturerDeviceID);

    // Publish Hardware Version and Software Version
    toMqttQueueWithSuffix(base_device, "hw_revision", deviceinfo.HardwareVersion);
    toMqttQueueWithSuffix(base_device, "hardware_options", deviceinfo.HardwareOptions);
    toMqttQueueWithSuffix(base_device, "sw_version", deviceinfo.SoftwareVersion);

    // Publish Uptime in seconds and in human-readable format (days, hours, minutes, seconds)
    toMqttQueueWithSuffixNumber(base_device, "uptime", deviceinfo.OddRunTime);
    toMqttQueueWithSuffix(base_device, "uptime_fmt", deviceinfo.getOddRunTimeStr());

    // Publish Power On Times
    toMqttQueueWithSuffixNumber(base_device, "power_up_times", deviceinfo.PwrOnTimes);

    // Publish Device Name, Passcode, Manufacturing Date, Serial Number, User Data, Setup Passcode and User Data 2
    toMqttQueueWithSuffix(base_device, "device_name", deviceinfo.DeviceName);
    toMqttQueueWithSuffix(base_device, "device_passwd", deviceinfo.DevicePasscode);
    toMqttQueueWithSuffix(base_device, "manufacturing_date", deviceinfo.ManufacturingDate);
    toMqttQueueWithSuffix(base_device, "serial_number", deviceinfo.SerialNumber);
#ifndef V19
    toMqttQueueWithSuffix(base_device, "passcode", deviceinfo.Passcode);
#endif
    toMqttQueueWithSuffix(base_device, "user_data", deviceinfo.UserData);
    toMqttQueueWithSuffix(base_device, "setup_passcode", deviceinfo.SetupPasscode);
    toMqttQueueWithSuffix(base_device, "user_data2", deviceinfo.UserData2);

// Publish UART and CAN protocol numbers and enable status
    toMqttQueueWithSuffixNumber(base_device, "uart1_protocol_number", deviceinfo.UART1MPRTOLNbr);
    toMqttQueueWithSuffix(base_device, "uart1_protocol_txt", uart_protocol_number_str[deviceinfo.UART1MPRTOLNbr]);
    toMqttQueueWithSuffixNumber(base_device, "uart1_protocol_enable", deviceinfo.UART1MPRTOLEnable);
    toMqttQueueWithSuffixNumber(base_device, "can_protocol_number", deviceinfo.CANMPRTOLNbr);
    toMqttQueueWithSuffix(base_device, "can_protocol_txt", can_protocol_number_str[deviceinfo.CANMPRTOLNbr]);
    toMqttQueueWithSuffixNumber(base_device, "uart_protocol_enable_0_15", deviceinfo.UARTMPRTOLEnable0_15);
    toMqttQueueWithSuffixNumber(base_device, "uart2_protocol_number", deviceinfo.UART2MPRTOLNbr);
    toMqttQueueWithSuffix(base_device, "uart2_protocol_txt", uart_protocol_number_str[deviceinfo.UART2MPRTOLNbr]);
    toMqttQueueWithSuffixNumber(base_device, "uart2_protocol_enable", deviceinfo.UART2MPRTOLEnable);
    toMqttQueueWithSuffixNumber(base_device, "uart_protocol_lib_version", deviceinfo.UARTMPTLVer);

// Publish trigger values for LCD buzzer and dry contacts
    toMqttQueueWithSuffixNumber(base_device, "lcd_buzzer_trigger", deviceinfo.LCDBuzzerTrigger);
    toMqttQueueWithSuffix(base_device, "lcd_buzzer_trigger_txt", Trigger_values_str[deviceinfo.LCDBuzzerTrigger]);
    toMqttQueueWithSuffixNumber(base_device, "lcd_buzzer_trigger_value", deviceinfo.LCDBuzzerTriggerVal);
    toMqttQueueWithSuffixNumber(base_device, "lcd_buzzer_release_value", deviceinfo.LCDBuzzerReleaseVal);
    toMqttQueueWithSuffixNumber(base_device, "dry1_trigger", deviceinfo.DRY1Trigger);
    toMqttQueueWithSuffix(base_device, "dry1_trigger_txt", Trigger_values_str[deviceinfo.DRY1Trigger]);
    toMqttQueueWithSuffixNumber(base_device, "dry1_trigger_value", deviceinfo.DRY1TriggerVal);
    toMqttQueueWithSuffixNumber(base_device, "dry1_release_value", deviceinfo.DRY1ReleaseVal);
    toMqttQueueWithSuffixNumber(base_device, "dry2_trigger", deviceinfo.DRY2Trigger);
    toMqttQueueWithSuffix(base_device, "dry2_trigger_txt", Trigger_values_str[deviceinfo.DRY2Trigger]);
    toMqttQueueWithSuffixNumber(base_device, "dry2_trigger_value", deviceinfo.DRY2TriggerVal);
    toMqttQueueWithSuffixNumber(base_device, "dry2_release_value", deviceinfo.DRY2ReleaseVal);
    toMqttQueueWithSuffixNumber(base_device, "can_protocol_lib_version", deviceinfo.CANMPTLVer);

    // Publish RCV Time and RFV Time
    toMqttQueueWithSuffixFloat(base_device, "rcv_time", static_cast<float>(deviceinfo.RCVTime) * 0.1f, 1); // Assuming RCVTime is in 0.1h units
    toMqttQueueWithSuffixFloat(base_device, "rfv_time", static_cast<float>(deviceinfo.RFVTime) * 0.1f, 1); // Assuming RFVTime is in 0.1h units

}

CellData celldata;
bool has_cell_data = false;
CellDataOld cdOld; // Array to store old values, used for comparison and change detection

void readCellDataRecord(void *message, const char *devicename, int64_t timestamp)
{
    uint32_t start_time = millis();
    currentRecordTimestamp = timestamp;
    
    // if first run initialize lastDataReceivedTime and lastPublishTimeCellData with the current time and return without processing the data.
    if (first_run)
    {
        lastDataReceivedTime = start_time;
        lastPublishTimeCellData = start_time;
        first_run = false;
        return;
    }
    
    // Copy the incoming message into the celldata structure for processing
    memcpy(&celldata, message, message_length); // Kopiere 300 Bytes message in die Struktur

    // Calculate the time difference since the last data was received
    // and integrate the charge and discharge current over time to get the charged and discharged capacity
    float_t deltaT = (float_t)(start_time - lastDataReceivedTime) / 1000.0; // time in seconds
    lastDataReceivedTime = start_time;
        
    float_t batCurrent = (float_t)celldata.BatCurrent; // mA
    float_t heatCurrent = (float_t)celldata.HeatCurrent; // mA

    // Integration of charge/discharge current
    batCurrent > 0 ? (Q_charged += batCurrent * deltaT) : (Q_discharged += (-batCurrent) * deltaT); //mAs (milliampere-seconds)
    // Integration of heating current
    Q_heating += heatCurrent * deltaT; // mAs (milliampere-seconds)
        
    // If publish_delay is set and the time since the last publish is less than the delay, skip publishing
    if (publish_delay > 0 && (start_time - lastPublishTimeCellData) < (publish_delay * 1000)) return;

    uint32_t heapBeforeCycle = ESP.getFreeHeap();
        
    // Update the last publish time
    lastPublishTimeCellData = millis();
    
    // publishing values from here on if either the publish delay has passed

    // prepare charge and discharge in mAh with 3 decimal places
    Q_charged_mAh = Q_charged / 3600.0; // convert mAs to mAh
    Q_discharged_mAh = Q_discharged / 3600.0; // convert mAs to mAh
    Q_heating_mAh = Q_heating / 3600.0; // convert mAs to mAh
    dtostrf(Q_charged_mAh, 0, 3, Q_charged_mAh_str);
    dtostrf(Q_discharged_mAh, 0, 3, Q_discharged_mAh_str);
    dtostrf(Q_heating_mAh, 0, 3, Q_heating_mAh_str);
        
    celldata.prepareOutValues(); // Bereite die formatierten Strings für die Ausgabe vor
    has_cell_data = true;

    ensureCellTopicCache(devicename);
    const char *base_data = cellTopicCache.base_data;
    const char *base_debug = cellTopicCache.base_debug;

    // Publish Frame Counter
    char readcount_payload[16];
    snprintf(readcount_payload, sizeof(readcount_payload), "%u", celldata.FrameCounter);
    toMqttQueueWithSuffix(base_data, "readcount", readcount_payload);
    
    // Publish charge and discharge in mAh with change detection with 3 decimal places
    publishIfChangedWithSuffix(Q_charged_mAh_old, Q_charged_mAh, Q_charged_mAh_str, base_data, "battery_charged_mAh");
    publishIfChangedWithSuffix(Q_discharged_mAh_old, Q_discharged_mAh, Q_discharged_mAh_str, base_data, "battery_discharged_mAh");
    // Publish heating in mAh with change detection with 3 decimal places
    publishIfChangedWithSuffix(Q_heating_mAh_old, Q_heating_mAh, Q_heating_mAh_str, base_data, "heat_Q_mAh");
    // after publishing these values, reset all Values to zero. The next integration cycle will start fresh.
    // These values are representing the the values vor the time range of "publish_delay" cycle. Building the sum must be done outside (e.g. in influx db or other storage) 
    // Reset all integration values to zero for the next cycle
    Q_charged = 0; Q_discharged = 0; Q_heating = 0; Q_charged_mAh = 0; Q_discharged_mAh = 0; Q_heating_mAh = 0;  Q_charged_mAh_old = 0; Q_discharged_mAh_old = 0; Q_heating_mAh_old = 0;

    if (debug_flg_full)
    {
        char message_base64[base64::encodeLength(message_length)];                   // Buffer für die Base64-kodierte Nachricht
        uint8_t *rawDataPtr = (uint8_t *)&celldata;                       // Zeiger auf die Rohdaten der Struktur
        base64::encode((const uint8_t *)rawDataPtr, message_length, message_base64); // Base64-kodieren der Rohdaten);
        char rawdata_topic[192];
        snprintf(rawdata_topic, sizeof(rawdata_topic), "%s%s", base_debug, "rawdata");
        toMqttQueueRawData(rawdata_topic, message_base64, strlen(message_base64));
    }

    // Cell Voltages
    for (uint8_t i = 0; i < 32; i++)
    {
        if (i > configinfo.CellCount[0] - 1){
            continue;
        }
        publishIfChanged(cdOld.CellVol[i], celldata.CellVol[i], celldata.CellVol_fmt[i], cellTopicCache.cell_voltage[i]);
    }

    // CellSta as bitmask
    if (debug_flg)
    {
        publishIfChangedWithSuffix(cdOld.CellSta, celldata.CellSta, celldata.CellSta_fmt, base_data, "cells_used");
    }

    // Cell Average Voltage
    publishIfChangedWithSuffix(cdOld.CellVolAve, celldata.CellVolAve, celldata.CellVolAve_fmt, base_data, "cells/voltage/cell_avg_voltage");

    // Cell Voltage Difference
    publishIfChangedWithSuffix(cdOld.CellVdifMax, celldata.CellVdifMax, celldata.CellVdifMax_fmt, base_data, "cells/voltage/cell_diff_voltage");

    // High Voltage Cell and High Cell Voltage
    uint8_t oldMaxVolCellNbr = cdOld.MaxVolCellNbr; // store oldMaxVolCellNbr for second use in High Cell Voltage, afther first use cdOld.MaxVolCellNbr = celldata.MaxVolCellNbr!;
    publishIfChangedWithSuffix(cdOld.MaxVolCellNbr, celldata.MaxVolCellNbr, celldata.MaxVolCellNbr_fmt, base_data, "cells/voltage/high_voltage_cell_Nbr");
    publishIfChangedWithSuffix(oldMaxVolCellNbr, celldata.MaxVolCellNbr, celldata.HighCellVoltage_fmt, base_data, "cells/voltage/high_voltage_cell_voltage");

    // Low Voltage Cell and Low Cell Voltage
    uint8_t oldMinVolCellNbr = cdOld.MinVolCellNbr; // store old MinVolCellNbr for second use in Low Cell Voltage, afther first use cdOld.MinVolCellNbr = celldata.MinVolCellNbr!;
    publishIfChangedWithSuffix(cdOld.MinVolCellNbr, celldata.MinVolCellNbr, celldata.MinVolCellNbr_fmt, base_data, "cells/voltage/low_voltage_cell_Nbr");
    publishIfChangedWithSuffix(oldMinVolCellNbr, celldata.MinVolCellNbr, celldata.LowCellVoltage_fmt, base_data, "cells/voltage/low_voltage_cell_voltage");

    // Cell resistances
    for (uint8_t i = 0; i < 32; i++)
    {
        if (i > configinfo.CellCount[0] - 1){
            continue;
        }
        publishIfChanged(cdOld.CellWireRes[i], celldata.CellWireRes[i], celldata.CellWireRes_fmt[i], cellTopicCache.cell_wire_res[i]);
    }

    // Temp MOSFET
    publishIfChangedWithSuffix(cdOld.TempMos, celldata.TempMos, celldata.TempMos_fmt, base_data, "temperatures/temp_mosfet");

    // Cell Wire Resistance Status as bitmask
    if (debug_flg)
    {
        publishIfChangedWithSuffix(cdOld.CellWireResSta, celldata.CellWireResSta, celldata.CellWireResSta_fmt, base_data, "cell_resistance_alert");
    }

    // Battery Total Voltage
    publishIfChangedWithSuffix(cdOld.BatVol, celldata.BatVol, celldata.BatVol_fmt, base_data, "battery_voltage");

    // Battery Power
    publishIfChangedWithSuffix(cdOld.BatWatt, celldata.BatWatt, celldata.BatWatt_fmt, base_data, "battery_power");

    // Battery Current
    publishIfChangedWithSuffix(cdOld.BatCurrent, celldata.BatCurrent, celldata.BatCurrent_fmt, base_data, "battery_current");

    // Signed Battery Power for MQTT
    // this is to have the correct sign for the power (discharging "-" or charging)
    char signed_BatWatt_str[32];
    dtostrf((celldata.BatCurrent < 0 ? (float)(0 - celldata.BatWatt * 0.001) : (float)(celldata.BatWatt * 0.001)), 0, 3, signed_BatWatt_str); // to have the correct sign for the power (discharging "-" or charging)
    publishIfChangedWithSuffix(battery_power_calculated, celldata.BatWatt, signed_BatWatt_str, base_data, "battery_power_calculated");

    // Batterie Temp Sensor 1
    publishIfChangedWithSuffix(cdOld.TempBat1, celldata.TempBat1, celldata.TempBat1_fmt, base_data, "temperatures/temp_sensor1");

    // Batterie Temp Sensor 2
    publishIfChangedWithSuffix(cdOld.TempBat2, celldata.TempBat2, celldata.TempBat2_fmt, base_data, "temperatures/temp_sensor2");

    // Alarms as raw dezimal, bitmask and resolved alarms according to BMS RS485 ModbusV1.1 2024.02 Page 10
    publishIfChangedWithSuffix(cdOld.AlarmBitMask, celldata.AlarmBitMask, celldata.Alarm_raw_fmt, base_data, "alarms/alarm_raw");

    publishIfChangedWithSuffix(cdOld.AlarmBitMask, celldata.AlarmBitMask, celldata.AlarmBitMask_fmt, base_data, "alarms/alarms_mask");
    for (int i = 0; i < 29; ++i)
    {
        char alarm_topic[192];
        snprintf(alarm_topic, sizeof(alarm_topic), "%salarms/%s", base_data, celldata.AlarmsTopics[i]);
        publishIfChanged(cdOld.AlarmBitMask, celldata.AlarmBitMask, celldata.AlarmsValue_fmt[i], alarm_topic);
    }

    // Balance Current
    publishIfChangedWithSuffix(cdOld.BalanCurrent, celldata.BalanCurrent, celldata.BalanCurrent_fmt, base_data, "balance_current");

    // Balance Status
    publishIfChangedWithSuffix(cdOld.BalanSta, celldata.BalanSta, celldata.BalanSta_fmt, base_data, "balance_status");

    // State of Charge
    publishIfChangedWithSuffix(cdOld.SOCStateOfcharge, celldata.SOCStateOfcharge, celldata.SOCStateOfcharge_fmt, base_data, "battery_soc");

    // Battery Capacity Remaining
    publishIfChangedWithSuffix(cdOld.SOCCapRemain, celldata.SOCCapRemain, celldata.SOCCapRemain_fmt, base_data, "battery_capacity_remaining");

    // Battery Capacity Total
    publishIfChangedWithSuffix(cdOld.SOCFullChargeCap, celldata.SOCFullChargeCap, celldata.SOCFullChargeCap_fmt, base_data, "battery_capacity_total");

    // Battery Cycle Count
    publishIfChangedWithSuffix(cdOld.SOCCycleCount, celldata.SOCCycleCount, celldata.SOCCycleCount_fmt, base_data, "battery_cycle_count");

    // Battery Cycle Capacity Total
    publishIfChangedWithSuffix(cdOld.SOCCycleCap, celldata.SOCCycleCap, celldata.SOCCycleCap_fmt, base_data, "battery_cycle_capacity_total");

    // Battery SOH
    publishIfChangedWithSuffix(cdOld.SOCSOH, celldata.SOCSOH, celldata.SOCSOH_fmt, base_data, "battery_soh");

    // Battery Precharge Status
    publishIfChangedWithSuffix(cdOld.Precharge, celldata.Precharge, celldata.Precharge_fmt, base_data, "battery_precharge_status");

    // Battery User Alarm 1
    publishIfChangedWithSuffix(cdOld.UserAlarm, celldata.UserAlarm, celldata.UserAlarm_fmt, base_data, "battery_user_alarm1");

    // Battery Total Runtime in seconds and in human-readable format
    publishIfChangedWithSuffix(cdOld.RunTime, celldata.RunTime, celldata.RunTime_fmt, base_data, "battery_total_runtime_sec");
    publishIfChangedWithSuffix(cdOld.RunTime2, celldata.RunTime, celldata.RunTime_fmt_dhms, base_data, "battery_total_runtime_fmt");

    // Charging MOSFET Status
    publishIfChangedWithSuffix(cdOld.Charge, celldata.Charge, celldata.Charge_fmt, base_data, "charging_mosfet_status");

    // Discharging MOSFET Status
    publishIfChangedWithSuffix(cdOld.Discharge, celldata.Discharge, celldata.Discharge_fmt, base_data, "discharging_mosfet_status");

    // Battery User Alarm 2
    publishIfChangedWithSuffix(cdOld.UserAlarm2, celldata.UserAlarm2, celldata.UserAlarm2_fmt, base_data, "battery_user_alarm2");

    // Time Discharge Over Current Protection Release (timeDcOCPR)
    publishIfChangedWithSuffix(cdOld.TimeDcOCPR, celldata.TimeDcOCPR, celldata.TimeDcOCPR_fmt, base_data, "timeDcOCPR");

    // Time Discharge Short Circuit Protection Release (timeDcSCPR)
    publishIfChangedWithSuffix(cdOld.TimeDcSCPR, celldata.TimeDcSCPR, celldata.TimeDcSCPR_fmt, base_data, "timeDcSCPR");

    // Time Charge Over Current Protection Release (timeCOCPR)
    publishIfChangedWithSuffix(cdOld.TimeCOCPR, celldata.TimeCOCPR, celldata.TimeCOCPR_fmt, base_data, "timeCOCPR");

    // Time Charge Short Circuit Protection Release (timeCSCPR)
    publishIfChangedWithSuffix(cdOld.TimeCSCPR, celldata.TimeCSCPR, celldata.TimeCSCPR_fmt, base_data, "timeCSCPR");

    // Time Under Voltage Protection Release (timeUVPR)
    publishIfChangedWithSuffix(cdOld.TimeUVPR, celldata.TimeUVPR, celldata.TimeUVPR_fmt, base_data, "timeUVPR");

    // Time Over Voltage Protection Release (timeOVPR)
    publishIfChangedWithSuffix(cdOld.TimeOVPR, celldata.TimeOVPR, celldata.TimeOVPR_fmt, base_data, "timeOVPR");

    // Temperature Sensor Absent Mask as raw dezimal, bitmask and resolved according to BMS RS485 ModbusV1.1 2024.02 Page 11
    publishIfChangedWithSuffix(cdOld.TempSensorAbsentMask, celldata.TempSensorAbsentMask, celldata.TempSensorAbsent_fmt, base_data, "temperatures/temp_sensor_absent");
    if (debug_flg)
    {
        publishIfChangedWithSuffix(cdOld.TempSensorAbsentMask, celldata.TempSensorAbsentMask, celldata.TempSensorAbsentMask_fmt, base_data, "temperatures/temp_sensor_absent_mask");
    }
    for (int i = 0; i < 6; ++i)
    {
        char temp_absent_topic[192];
        snprintf(temp_absent_topic, sizeof(temp_absent_topic), "%stemperatures/%s", base_data, celldata.TempSensorsAbsentTopics[i]);
        publishIfChanged(cdOld.TempSensorAbsentMask, celldata.TempSensorAbsentMask, celldata.TempSensAbsentValues_fmt[i], temp_absent_topic);
    }

    // Battery Heating
    publishIfChangedWithSuffix(cdOld.Heating, celldata.Heating, celldata.Heating_fmt, base_data, "temperatures/battery_heating");

    // Time Emergency
    publishIfChangedWithSuffix(cdOld.TimeEmergency, celldata.TimeEmergency, celldata.TimeEmergency_fmt, base_data, "time_emergency");

    // Heating Current
    publishIfChangedWithSuffix(cdOld.HeatCurrent, celldata.HeatCurrent, celldata.HeatCurrent_fmt, base_data, "heat_current");

    // calculate Heating Power (HeatCurrent is in mA and BatVol is in mV!)
    // some bms report negative heating power, we only consider positive values !
    celldata.HeatCurrent < 0 ? heating_power = (float)celldata.HeatCurrent * celldata.BatVol * -0.000001 :
        heating_power = (float)celldata.HeatCurrent * celldata.BatVol * 0.000001; // HeatCurrent in mA, BatVol in mV, result in W
    // debug calculation for heating power
    // int zufallszahl = distrib(gen);
    // DEBUG_PRINTF("Random HeatCurrent value: %d\n", zufallszahl);
    //heating_power = zufallszahl * celldata.BatVol * 0.000001; // HeatCurrent in mA, BatVol in mV, result in W debug
    snprintf(heating_power_str, sizeof(heating_power_str), "%.3f", heating_power);
    publishIfChangedWithSuffix(heating_power_old, heating_power, heating_power_str, base_data, "heat_power");
    heating_power_old = heating_power;

    // System run ticks, unit: 0.1s, range: 0~4294967295
    publishIfChangedWithSuffix(cdOld.SysRunTicks, celldata.SysRunTicks, celldata.SysRunTicks_fmt, base_data, "sys_run_ticks");

    // Batterie Temp Sensor3
    publishIfChangedWithSuffix(cdOld.TempBat3, celldata.TempBat3, celldata.TempBat3_fmt, base_data, "temperatures/temp_sensor3");

    // Batterie Temp Sensor4
    if (celldata.TempBat4 > 1200 || celldata.TempBat4 < -400)
    { // if the value is out of range, it could be that the sensor is not present or not working, so we publish a separate topic for this
        publishIfChangedWithSuffix(cdOld.TempBat4, celldata.TempBat4, "out of range", base_data, "temperatures/temp_sensor4");
    }
    else
    {
        publishIfChangedWithSuffix(cdOld.TempBat4, celldata.TempBat4, celldata.TempBat4_fmt, base_data, "temperatures/temp_sensor4");
    }

    // Batterie Temp Sensor5
    if (celldata.TempBat5 > 1200 || celldata.TempBat5 < -400)
    { // if the value is out of range, it could be that the sensor is not present or not working, so we publish a separate topic for this
        publishIfChangedWithSuffix(cdOld.TempBat5, celldata.TempBat5, "out of range", base_data, "temperatures/temp_sensor5");
    }
    else
    {
        publishIfChangedWithSuffix(cdOld.TempBat5, celldata.TempBat5, celldata.TempBat5_fmt, base_data, "temperatures/temp_sensor5");
    }

    // RTC Ticks
    publishIfChangedWithSuffix(cdOld.RTCTicks, celldata.RTCTicks, celldata.RTCTicks_fmt, base_data, "rtc_ticks");

    // TimeEnterSleep
    publishIfChangedWithSuffix(cdOld.TimeEnterSleep, celldata.TimeEnterSleep, celldata.TimeEnterSleep_fmt, base_data, "time_enter_sleep");

    // PCLModuleSta
    publishIfChangedWithSuffix(cdOld.PCLModuleSta, celldata.PCLModuleSta, celldata.PCLModuleSta_fmt, base_data, "pcl_module_status");

    // ChargeStatusTime
    publishIfChangedWithSuffix(cdOld.ChargeStatusTime, celldata.ChargeStatusTime, celldata.ChargeStatusTime_fmt, base_data, "charge_status_time");

    // ChargeStatus
    publishIfChangedWithSuffix(cdOld.ChargeStatus, celldata.ChargeStatus, celldata.ChargeStatus_fmt, base_data, "charge_status");

    // Dry1Contact
    publishIfChangedWithSuffix(cdOld.DryContact1, celldata.check_bit(celldata.DryContactMask, 2), celldata.Dry1Contact_fmt, base_data, "dry_contact_1");
    
    // Dry2Contact
    publishIfChangedWithSuffix(cdOld.DryContact2, celldata.check_bit(celldata.DryContactMask, 4), celldata.Dry2Contact_fmt, base_data, "dry_contact_2");

    uint32_t heapAfterCycle = ESP.getFreeHeap();
    int32_t heapDelta = static_cast<int32_t>(heapBeforeCycle) - static_cast<int32_t>(heapAfterCycle);

    parserPerfFrameCount++;
    parserPerfHeapBeforeMin = std::min(parserPerfHeapBeforeMin, heapBeforeCycle);
    parserPerfHeapAfterMin = std::min(parserPerfHeapAfterMin, heapAfterCycle);
    parserPerfHeapDeltaMax = std::max(parserPerfHeapDeltaMax, heapDelta);
    parserPerfHeapDeltaSum += heapDelta;

    if (millis() - parserPerfLastLogMs >= PARSER_PERF_LOG_INTERVAL_MS)
    {
        uint32_t perfLogIntervalSeconds = PARSER_PERF_LOG_INTERVAL_MS / 1000;
        
        DEBUG_PRINTF(
            "Parser perf %lus: frames=%lu heap_before_min=%lu heap_after_min=%lu heap_delta_max=%ld heap_delta_avg=%ld\n",
            static_cast<unsigned long>(perfLogIntervalSeconds),
            static_cast<unsigned long>(parserPerfFrameCount),
            static_cast<unsigned long>(parserPerfHeapBeforeMin),
            static_cast<unsigned long>(parserPerfHeapAfterMin),
            static_cast<long>(parserPerfHeapDeltaMax),
            static_cast<long>(parserPerfHeapDeltaSum / static_cast<int64_t>(parserPerfFrameCount)));

        parserPerfLastLogMs = millis();
        parserPerfFrameCount = 0;
        parserPerfHeapBeforeMin = UINT32_MAX;
        parserPerfHeapAfterMin = UINT32_MAX;
        parserPerfHeapDeltaMax = 0;
        parserPerfHeapDeltaSum = 0;
    }

    if (debug_flg)
    {
        uint32_t MinFreeHeap = ESP.getMinFreeHeap();
        char timeBuffer[32];
        char finishCellMsg[192];
        String localTime = getLocalTimeString();

        strncpy(timeBuffer, localTime.c_str(), sizeof(timeBuffer) - 1);
        timeBuffer[sizeof(timeBuffer) - 1] = '\0';

        snprintf(
            finishCellMsg,
            sizeof(finishCellMsg),
            "%s: Finished parsing Cell data. Frame: %u (Processing time: %lu ms, Min Free Heap: %lu bytes)",
            timeBuffer,
            celldata.FrameCounter,
            static_cast<unsigned long>(millis() - start_time),
            static_cast<unsigned long>(MinFreeHeap));
        DEBUG_PRINTLN(finishCellMsg);
    }
}

ConfigInfo configinfo;
bool has_config_info = false;

void readConfigInfoRecord(void *message, const char *devicename, int64_t timestamp)
{
    // Startzeit für die Verarbeitung des Datensatzes
    // uint32_t start_time = millis();
    currentRecordTimestamp = timestamp;

    // Kopiere die empfangenen Bytes in die ConfigInfo-Struktur
    memcpy(&configinfo, message, message_length); // Kopiere 300 Bytes in die Struktur
    has_config_info = true;
    configinfo.update_switches();

    ensureCellTopicCache(devicename);
    const char *base_config = cellTopicCache.base_config;

    // Veröffentliche die Konfigurationsdaten auf MQTT
    // Frame Counter
    toMqttQueueWithSuffixNumber(base_config, "read_count", configinfo.FrameCounter);
    // VolSmartSleep
    toMqttQueueWithSuffixFloat(base_config, "vol_smart_sleep", static_cast<float>(configinfo.VolSmartSleep) * 0.001f, 3);
    // VolCellUV
    toMqttQueueWithSuffixFloat(base_config, "vol_cell_uv", static_cast<float>(configinfo.VolCellUV) * 0.001f, 3);
    // VolCellUVPR
    toMqttQueueWithSuffixFloat(base_config, "vol_cell_uvpr", static_cast<float>(configinfo.VolCellUVPR) * 0.001f, 3);
    // VolCellOV
    toMqttQueueWithSuffixFloat(base_config, "vol_cell_ov", static_cast<float>(configinfo.VolCellOV) * 0.001f, 3);
    // VolCellOVPR
    toMqttQueueWithSuffixFloat(base_config, "vol_cell_ovpr", static_cast<float>(configinfo.VolCellOVPR) * 0.001f, 3);
    // VolBalanTrig
    toMqttQueueWithSuffixFloat(base_config, "vol_balan_trig", static_cast<float>(configinfo.VolBalanTrig) * 0.001f, 3);
    // VolSOC100%
    toMqttQueueWithSuffixFloat(base_config, "vol_100_percent", static_cast<float>(configinfo.VolSOC100percent) * 0.001f, 3);
    // VolSOC0%
    toMqttQueueWithSuffixFloat(base_config, "vol_0_percent", static_cast<float>(configinfo.VolSOC0percent) * 0.001f, 3);
    // VolCellRCV
    toMqttQueueWithSuffixFloat(base_config, "vol_cell_rcv", static_cast<float>(configinfo.VolCellRCV) * 0.001f, 3);
    // VolCellRFV
    toMqttQueueWithSuffixFloat(base_config, "vol_cell_rfv", static_cast<float>(configinfo.VolCellRFV) * 0.001f, 3);
    // VolSysPwrOff
    toMqttQueueWithSuffixFloat(base_config, "vol_sys_pwr_off", static_cast<float>(configinfo.VolSysPwrOff) * 0.001f, 3);
    // CurBatCOC
    toMqttQueueWithSuffixFloat(base_config, "cur_bat_coc", static_cast<float>(configinfo.CurBatCOC) * 0.001f, 3);
    // TIMBatCOCPDly
    toMqttQueueWithSuffixNumber(base_config, "time_bat_cocp_delay", configinfo.TimBatCOCPDly);
    // TIMBatCOCPRDDly
    toMqttQueueWithSuffixNumber(base_config, "time_bat_cocprd_delay", configinfo.TimBatCOCPRDly);
    // CurBatDcOC
    toMqttQueueWithSuffixFloat(base_config, "cur_bat_dc_oc", static_cast<float>(configinfo.CurBatDcOC) * 0.001f, 3);
    // TIMBatDcOCPDly
    toMqttQueueWithSuffixNumber(base_config, "time_bat_dc_ocp_delay", configinfo.TimBatDcOCPDly);
    // TIMBatDcOPRDDly
    toMqttQueueWithSuffixNumber(base_config, "time_bat_dc_oprd_delay", configinfo.TimBatDcOCPRDly);
    // TIMBatSCPRDly
    toMqttQueueWithSuffixNumber(base_config, "time_bat_scprd_delay", configinfo.TimBatSCPRDly);
    // CurBalanMax
    toMqttQueueWithSuffixFloat(base_config, "cur_balance_max", static_cast<float>(configinfo.CurBalanMax) * 0.001f, 3);
    // TMPBatCOT
    toMqttQueueWithSuffixFloat(base_config, "tmp_bat_cot", static_cast<float>(configinfo.TmpBatCOT) * 0.1f, 1);
    // TMPBatCOTPR
    toMqttQueueWithSuffixFloat(base_config, "tmp_bat_cotpr", static_cast<float>(configinfo.TmpBatCOTPR) * 0.1f, 1);
    // TMPBatDcOT
    toMqttQueueWithSuffixFloat(base_config, "tmp_bat_dc_ot", static_cast<float>(configinfo.TmpBatDcOT) * 0.1f, 1);
    // TMPBatDcOTPR
    toMqttQueueWithSuffixFloat(base_config, "tmp_bat_dc_otpr", static_cast<float>(configinfo.TmpBatDcOTPR) * 0.1f, 1);
    // TMPBatCUT
    toMqttQueueWithSuffixFloat(base_config, "tmp_bat_cut", static_cast<float>(configinfo.TmpBatCUT) * 0.1f, 1);
    // TMPBatCUTPR
    toMqttQueueWithSuffixFloat(base_config, "tmp_bat_cutpr", static_cast<float>(configinfo.TmpBatCUTPR) * 0.1f, 1);
    // TMPMosOT
    toMqttQueueWithSuffixFloat(base_config, "tmp_mos_ot", static_cast<float>(configinfo.TmpMosOT) * 0.1f, 1);
    // TMPMosOTPR
    toMqttQueueWithSuffixFloat(base_config, "tmp_mos_otpr", static_cast<float>(configinfo.TmpMosOTPR) * 0.1f, 1);
    // CellCount
    toMqttQueueWithSuffixNumber(base_config, "cell_count", configinfo.CellCount[0]);
    // BatChargeEN
    toMqttQueueWithSuffix(base_config, "switches/bat_charge_enabled", configinfo.BatChargeEN_fmt);
    // BatDisChargeEN
    toMqttQueueWithSuffix(base_config, "switches/bat_discharge_enabled", configinfo.BatDisChargeEN_fmt);
    // BalanEN
    toMqttQueueWithSuffix(base_config, "switches/balancing_enabled", configinfo.BalanEN_fmt);
    // CapBatCell
    toMqttQueueWithSuffixFloat(base_config, "cap_bat_cell", static_cast<float>(configinfo.CapBatCell) * 0.001f, 3);
    // SCPDelay
    toMqttQueueWithSuffixNumber(base_config, "scp_delay", configinfo.ScpDelay);
    // VolStartBalan
    toMqttQueueWithSuffixFloat(base_config, "vol_start_balance", static_cast<float>(configinfo.VolStartBalan) * 0.001f, 3);
    // DevAddr
    toMqttQueueWithSuffixNumber(base_config, "dev_address", configinfo.DevAddr);
    // TIMProdischarge
    toMqttQueueWithSuffixNumber(base_config, "tim_pro_discharge", configinfo.TimProdischarge);
    // HeatEN
    toMqttQueueWithSuffix(base_config, "switches/heating_enabled", configinfo.HeatEN);
    // Disable temp-sensor
    toMqttQueueWithSuffix(base_config, "switches/temp_sensor_disabled", configinfo.DisableTempSensor);
    // GPS Heartbeat
    toMqttQueueWithSuffix(base_config, "switches/gps_heartbeat", configinfo.GPSHeartbeat);
    // Port Switch
    toMqttQueueWithSuffix(base_config, "switches/port_switch", configinfo.PortSwitch);
    // LCD Always On
    toMqttQueueWithSuffix(base_config, "switches/lcd_always_on", configinfo.LCDAlwaysOn);
    // Special Charger
    toMqttQueueWithSuffix(base_config, "switches/special_charger", configinfo.SpecialCharger);
    // SmartSleep
    toMqttQueueWithSuffix(base_config, "switches/smart_sleep", configinfo.SmartSleep);
    // DisablePCLModule
    toMqttQueueWithSuffix(base_config, "switches/disable_pcl_module", configinfo.DisablePCLModule);
    // TimedStoredData
    toMqttQueueWithSuffix(base_config, "switches/timed_stored_data", configinfo.TimedStoredData);
    // ChargingFloatMode
    toMqttQueueWithSuffix(base_config, "switches/charging_float_mode", configinfo.ChargingFloatMode);
    // TMPHeatingStart
    toMqttQueueWithSuffixNumber(base_config, "tmp_heating_start", configinfo.TmpHeatingStart);
    // TMPHeatingStop
    toMqttQueueWithSuffixNumber(base_config, "tmp_heating_stop", configinfo.TmpHeatingStop);
    // TIMSmartSleep
    toMqttQueueWithSuffixNumber(base_config, "time_smart_sleep", configinfo.TimSmartSleep);
    // CellConWireRes
    for (int i = 0; i < 32; ++i){
        if (i > configinfo.CellCount[0] - 1){
            continue;
        }
        toMqttQueue(cellTopicCache.cell_config_wire_res[i], configinfo.CellConWireRes_fmt[i]);
    }
}

void republishCachedRecords(const char *devicename)
{
    if (devicename == nullptr || devicename[0] == '\0')
    {
        return;
    }

    int64_t republishTimestamp = currentEpochMillis(); // cached records have no frame timestamp of their own, use current time

    if (has_device_info)
    {
        readDeviceInfoRecord(&deviceinfo, devicename, republishTimestamp);
    }
    if (has_config_info)
    {
        readConfigInfoRecord(&configinfo, devicename, republishTimestamp);
    }
    if (has_cell_data)
    {
        readCellDataRecord(&celldata, devicename, republishTimestamp);
    }
}
