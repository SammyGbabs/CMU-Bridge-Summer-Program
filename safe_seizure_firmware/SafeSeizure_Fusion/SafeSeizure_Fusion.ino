/* Edge Impulse fusion example — with SafeSeizure logic added (v4).
 *
 * IMPORTANT: the sensor tables + sampling code below are your ORIGINAL
 * fusion example, UNCHANGED, so predictions stay correct (accel is scaled
 * to m/s2, axis order comes from the model). The only additions are marked
 * with  // === SAFESEIZURE ===  blocks: BLE, LED, and the state machine.
 *
 * v4 change: cancel-during-SUSPECTED is now done from the phone app
 * (a "Cancel" button that writes 0 to the alarm characteristic), not
 * from a physical tap on the device. This removes the shake-vs-tap
 * ambiguity — the same accelerometer that detects a seizure was too
 * easily fooled into detecting taps during ongoing shaking.
 * The full alarm is also dismissed by phone (unchanged from v3).
 *
 * BLE contract for the mobile app:
 *   Alarm characteristic 19B10001 — read/notify/write
 *     device -> phone (notify): 0 normal | 2 suspected | 1 alarm
 *     phone  -> device (write): 0 = cancel (during SUSPECTED)
 *                                        or dismiss (during ALARM)
 *   Motion char 19B10002, Rotation char 19B10003 — read/notify float
 */

/* Includes ---------------------------------------------------------------- */
#include <Epileptic_Seizure_inferencing.h>
#include <Arduino_BMI270_BMM150.h>
#include <Arduino_LPS22HB.h>
#include <Arduino_HS300x.h>
#include <Arduino_APDS9960.h>
#include <ArduinoBLE.h>            // === SAFESEIZURE ===

enum sensor_status { NOT_USED = -1, NOT_INIT, INIT, SAMPLED };

typedef struct{
    const char *name;
    float *value;
    uint8_t (*poll_sensor)(void);
    bool (*init_sensor)(void);
    sensor_status status;
} eiSensors;

/* Constant defines -------------------------------------------------------- */
#define CONVERT_G_TO_MS2    9.80665f
#define MAX_ACCEPTED_RANGE  2.0f
#define N_SENSORS     18

/* === SAFESEIZURE: tunables ============================================== */
static const float SEIZURE_THRESHOLD           = 0.60f;   // per-window confidence
static const int   CONSECUTIVE_HITS_TO_SUSPECT = 1;       // windows -> suspected (2 or 3 for the demo; 1 was solo-test only)
static const unsigned long CANCEL_WINDOW_MS     = 10000;  // 10s for the caregiver's phone Cancel button
static const char* SEIZURE_LABEL               = "Seizure";

/* === SAFESEIZURE: BLE =================================================== */
BLEService seizureService("19B10000-E8F2-537E-4F6C-D104768A1214");
BLEByteCharacteristic seizureAlarmChar(
    "19B10001-E8F2-537E-4F6C-D104768A1214",
    BLERead | BLENotify | BLEWrite);

// Motion intensity (m/s^2 above rest) and rotation activity (deg/s magnitude),
// pushed once per inference window (~2s) for the app's live monitoring UI.
// Sent as float (4 bytes, little-endian).
BLEFloatCharacteristic motionIntensityChar(
    "19B10002-E8F2-537E-4F6C-D104768A1214",
    BLERead | BLENotify);
BLEFloatCharacteristic rotationActivityChar(
    "19B10003-E8F2-537E-4F6C-D104768A1214",
    BLERead | BLENotify);

/* === SAFESEIZURE: state + LED ========================================== */
enum DeviceState { MONITORING, SUSPECTED, ALARM };
static DeviceState state = MONITORING;
static int  seizureStreak = 0;
static unsigned long suspectedSince = 0;

void setLED(bool r, bool g, bool b) {   // active LOW
    digitalWrite(LEDR, r ? LOW : HIGH);
    digitalWrite(LEDG, g ? LOW : HIGH);
    digitalWrite(LEDB, b ? LOW : HIGH);
}

/* Forward declarations ---------------------------------------------------- */
float ei_get_sign(float number);
bool init_IMU(void); bool init_HTS(void); bool init_BARO(void); bool init_APDS(void);
uint8_t poll_acc(void); uint8_t poll_gyr(void); uint8_t poll_mag(void);
uint8_t poll_HTS(void); uint8_t poll_BARO(void);
uint8_t poll_APDS_color(void); uint8_t poll_APDS_proximity(void); uint8_t poll_APDS_gesture(void);

/* Private variables ------------------------------------------------------- */
static const bool debug_nn = false;
static float data[N_SENSORS];
static bool ei_connect_fusion_list(const char *input_list);
static int8_t fusion_sensors[N_SENSORS];
static int fusion_ix = 0;

eiSensors sensors[] =
{
    "accX", &data[0], &poll_acc, &init_IMU, NOT_USED,
    "accY", &data[1], &poll_acc, &init_IMU, NOT_USED,
    "accZ", &data[2], &poll_acc, &init_IMU, NOT_USED,
    "gyrX", &data[3], &poll_gyr, &init_IMU, NOT_USED,
    "gyrY", &data[4], &poll_gyr, &init_IMU, NOT_USED,
    "gyrZ", &data[5], &poll_gyr, &init_IMU, NOT_USED,
    "magX", &data[6], &poll_mag, &init_IMU, NOT_USED,
    "magY", &data[7], &poll_mag, &init_IMU, NOT_USED,
    "magZ", &data[8], &poll_mag, &init_IMU, NOT_USED,
    "temperature", &data[9], &poll_HTS, &init_HTS, NOT_USED,
    "humidity", &data[10], &poll_HTS, &init_HTS, NOT_USED,
    "pressure", &data[11], &poll_BARO, &init_BARO, NOT_USED,
    "red", &data[12], &poll_APDS_color, &init_APDS, NOT_USED,
    "green", &data[13], &poll_APDS_color, &init_APDS, NOT_USED,
    "blue", &data[14], &poll_APDS_color, &init_APDS, NOT_USED,
    "brightness", &data[15], &poll_APDS_color, &init_APDS, NOT_USED,
    "proximity", &data[16], &poll_APDS_proximity, &init_APDS, NOT_USED,
    "gesture", &data[17], &poll_APDS_gesture,&init_APDS, NOT_USED,
};

/* ------------------------------------------------------------------------- */
void setup()
{
    Serial.begin(115200);
    // NOTE: commented out so the device runs untethered (power bank / phone).
    // Re-enable if you want it to wait for the Serial Monitor during testing.
    // while (!Serial);
    Serial.println("SafeSeizure — Sensor Fusion Inference\r\n");

    // === SAFESEIZURE: LED ===
    pinMode(LEDR, OUTPUT); pinMode(LEDG, OUTPUT); pinMode(LEDB, OUTPUT);
    setLED(false, false, true);   // blue = booting

    if(ei_connect_fusion_list(EI_CLASSIFIER_FUSION_AXES_STRING) == false) {
        ei_printf("ERR: Errors in sensor list detected\r\n");
        return;
    }

    for(int i = 0; i < fusion_ix; i++) {
        if (sensors[fusion_sensors[i]].status == NOT_INIT) {
            sensors[fusion_sensors[i]].status = (sensor_status)sensors[fusion_sensors[i]].init_sensor();
            if (!sensors[fusion_sensors[i]].status) {
              ei_printf("%s axis sensor initialization failed.\r\n", sensors[fusion_sensors[i]].name);
            } else {
              ei_printf("%s axis sensor initialization successful.\r\n", sensors[fusion_sensors[i]].name);
            }
        }
    }

    // === SAFESEIZURE: BLE ===
    if (!BLE.begin()) {
        ei_printf("Failed to start BLE!\r\n");
        while (1) { setLED(true,false,false); delay(100); setLED(false,false,false); delay(100); }
    }
    BLE.setLocalName("SafeSeizure");
    BLE.setAdvertisedService(seizureService);
    seizureService.addCharacteristic(seizureAlarmChar);
    seizureService.addCharacteristic(motionIntensityChar);
    seizureService.addCharacteristic(rotationActivityChar);
    BLE.addService(seizureService);
    seizureAlarmChar.writeValue((uint8_t)0);
    motionIntensityChar.writeValue(0.0f);
    rotationActivityChar.writeValue(0.0f);
    BLE.advertise();
    ei_printf("BLE ready. Advertising as 'SafeSeizure'.\r\n");
    setLED(false, false, true);
}

/* === SAFESEIZURE: has the phone written 0? (either Cancel or Dismiss) === */
bool phoneCancelled() {
    if (seizureAlarmChar.written()) {
        return (seizureAlarmChar.value() == 0);
    }
    return false;
}

/* ------------------------------------------------------------------------- */
void loop()
{
    BLEDevice central = BLE.central();   // === SAFESEIZURE ===
    BLE.poll();                          // === SAFESEIZURE: service BLE stack at top of loop too

    if (EI_CLASSIFIER_RAW_SAMPLES_PER_FRAME != fusion_ix) {
        ei_printf("ERR: Sensors don't match the sensors required in the model\r\n"
        "Following sensors are required: %s\r\n", EI_CLASSIFIER_FUSION_AXES_STRING);
        return;
    }

    // ---- sample one window (ORIGINAL sampling) --
    float buffer[EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE] = { 0 };

    for (size_t ix = 0; ix < EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE; ix += EI_CLASSIFIER_RAW_SAMPLES_PER_FRAME) {
        int64_t next_tick = (int64_t)micros() + ((int64_t)EI_CLASSIFIER_INTERVAL_MS * 1000);

        for(int i = 0; i < fusion_ix; i++) {
            if (sensors[fusion_sensors[i]].status == INIT) {
                sensors[fusion_sensors[i]].poll_sensor();
                sensors[fusion_sensors[i]].status = SAMPLED;
            }
            if (sensors[fusion_sensors[i]].status == SAMPLED) {
                buffer[ix + i] = *sensors[fusion_sensors[i]].value;
                sensors[fusion_sensors[i]].status = INIT;
            }
        }

        // === SAFESEIZURE: service the BLE stack every sample tick so the phone's
        // GATT operations (service discovery, subscriptions, writes) don't time out
        // while we're deep in a 2-second sample+inference window. ===
        BLE.poll();

        int64_t wait_time = next_tick - (int64_t)micros();
        if(wait_time > 0) delayMicroseconds(wait_time);
    }

    // ---- inference (ORIGINAL) ---------------------------------------------
    signal_t signal;
    int err = numpy::signal_from_buffer(buffer, EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE, &signal);
    if (err != 0) { ei_printf("ERR:(%d)\r\n", err); return; }

    ei_impulse_result_t result = { 0 };
    err = run_classifier(&signal, &result, debug_nn);
    if (err != EI_IMPULSE_OK) { ei_printf("ERR:(%d)\r\n", err); return; }

    // ---- extract seizure score --------------------------------------------
    float seizureScore = 0.0f;
    for (size_t ix = 0; ix < EI_CLASSIFIER_LABEL_COUNT; ix++) {
        if (strcmp(result.classification[ix].label, SEIZURE_LABEL) == 0)
            seizureScore = result.classification[ix].value;
    }

    // === SAFESEIZURE: publish motion intensity + rotation activity for the app ===
    // motionIntensity = |accel| - gravity (clamped >= 0). Zero at rest, spikes with motion.
    // rotationActivity = |gyro| in deg/s. Zero when still, spikes when rotating.
    float accelMag  = sqrtf(data[0]*data[0] + data[1]*data[1] + data[2]*data[2]);
    float rotMag    = sqrtf(data[3]*data[3] + data[4]*data[4] + data[5]*data[5]);
    float motionIntensity = accelMag - 9.80665f;
    if (motionIntensity < 0.0f) motionIntensity = 0.0f;
    motionIntensityChar.writeValue(motionIntensity);
    rotationActivityChar.writeValue(rotMag);

    // === SAFESEIZURE: check for phone-side cancel/dismiss once per loop.
    // The phone writes 0 to the alarm characteristic in two situations:
    //   - during SUSPECTED  -> user tapped "Cancel" on the phone (false alarm)
    //   - during ALARM      -> caregiver tapped "Dismiss" (they're on it)
    // Same mechanism, same byte, different meaning by state. ===
    bool cancelledByPhone = phoneCancelled();

    if (state == ALARM && cancelledByPhone) {
        state = MONITORING; seizureStreak = 0;
        seizureAlarmChar.writeValue((uint8_t)0);
        ei_printf("Alarm dismissed by phone. Resuming monitoring.\r\n");
    }

    if (seizureScore >= SEIZURE_THRESHOLD) seizureStreak++;
    else                                   seizureStreak = 0;

    // === SAFESEIZURE: state machine ===
    switch (state) {
        case MONITORING:
            if (seizureStreak >= CONSECUTIVE_HITS_TO_SUSPECT) {
                state = SUSPECTED; suspectedSince = millis();
                seizureAlarmChar.writeValue((uint8_t)2);   // phone: vibrate + show Cancel button
                ei_printf("SUSPECTED — waiting up to %lus for phone Cancel\r\n", CANCEL_WINDOW_MS/1000);
            }
            break;
        case SUSPECTED:
            if (cancelledByPhone) {
                state = MONITORING; seizureStreak = 0;
                seizureAlarmChar.writeValue((uint8_t)0);
                ei_printf("Suspected cancelled by phone. False alarm.\r\n");
            } else if (millis() - suspectedSince >= CANCEL_WINDOW_MS) {
                state = ALARM;                              // LATCH
                seizureAlarmChar.writeValue((uint8_t)1);    // phone: full alarm
                ei_printf(">>> SEIZURE ALARM — latched until phone Dismiss <<<\r\n");
            } else if (seizureStreak == 0) {
                state = MONITORING;
                seizureAlarmChar.writeValue((uint8_t)0);
                ei_printf("Motion normalised before escalation. Stand down.\r\n");
            }
            break;
        case ALARM:
            // Latched. Only a phone Dismiss (handled above) clears it.
            // Motion returning to normal (post-ictal stillness) does NOT silence.
            break;
    }

    // === SAFESEIZURE: LED ===
    switch (state) {
        case ALARM:     setLED(true, false, false); break;                       // red
        case SUSPECTED: setLED((millis()/200)%2, (millis()/200)%2, false); break;// flashing yellow
        case MONITORING:
            if (central && central.connected()) setLED(false, true, false);      // green
            else                                setLED(false, false, true);      // blue
            break;
    }

    ei_printf("Seizure: %.3f | |a|: %.1f | motion: %.1f | rot: %.1f | streak: %d | %s\r\n",
              seizureScore,
              accelMag,
              motionIntensity,
              rotMag,
              seizureStreak,
              state==ALARM?"ALARM(latched)":state==SUSPECTED?"SUSPECTED":"monitoring");
}

/* ================= ORIGINAL fusion helper functions (UNCHANGED) ========== */

#if !defined(EI_CLASSIFIER_SENSOR) || (EI_CLASSIFIER_SENSOR != EI_CLASSIFIER_SENSOR_FUSION && EI_CLASSIFIER_SENSOR != EI_CLASSIFIER_SENSOR_ACCELEROMETER)
#error "Invalid model for current sensor"
#endif

static int8_t ei_find_axis(char *axis_name)
{
    int ix;
    for(ix = 0; ix < N_SENSORS; ix++) {
        if(strstr(axis_name, sensors[ix].name)) { return ix; }
    }
    return -1;
}

static bool ei_connect_fusion_list(const char *input_list)
{
    char *buff;
    bool is_fusion = false;
    char *input_string = (char *)ei_malloc(strlen(input_list) + 1);
    if (input_string == NULL) { return false; }
    memset(input_string, 0, strlen(input_list) + 1);
    strncpy(input_string, input_list, strlen(input_list));
    memset(fusion_sensors, 0, N_SENSORS);
    fusion_ix = 0;
    buff = strtok(input_string, "+");
    while (buff != NULL) {
        int8_t found_axis = 0;
        is_fusion = false;
        found_axis = ei_find_axis(buff);
        if(found_axis >= 0) {
            if(fusion_ix < N_SENSORS) {
                fusion_sensors[fusion_ix++] = found_axis;
                sensors[found_axis].status = NOT_INIT;
            }
            is_fusion = true;
        }
        buff = strtok(NULL, "+ ");
    }
    ei_free(input_string);
    return is_fusion;
}

float ei_get_sign(float number) { return (number >= 0.0) ? 1.0 : -1.0; }

bool init_IMU(void) {
  static bool init_status = false;
  if (!init_status) { init_status = IMU.begin(); }
  return init_status;
}
bool init_HTS(void) {
  static bool init_status = false;
  if (!init_status) { init_status = HS300x.begin(); }
  return init_status;
}
bool init_BARO(void) {
  static bool init_status = false;
  if (!init_status) { init_status = BARO.begin(); }
  return init_status;
}
bool init_APDS(void) {
  static bool init_status = false;
  if (!init_status) { init_status = APDS.begin(); }
  return init_status;
}

uint8_t poll_acc(void) {
    if (IMU.accelerationAvailable()) {
        IMU.readAcceleration(data[0], data[1], data[2]);
        for (int i = 0; i < 3; i++) {
            if (fabs(data[i]) > MAX_ACCEPTED_RANGE) {
                data[i] = ei_get_sign(data[i]) * MAX_ACCEPTED_RANGE;
            }
        }
        data[0] *= CONVERT_G_TO_MS2;
        data[1] *= CONVERT_G_TO_MS2;
        data[2] *= CONVERT_G_TO_MS2;
    }
    return 0;
}
uint8_t poll_gyr(void) {
    if (IMU.gyroscopeAvailable()) { IMU.readGyroscope(data[3], data[4], data[5]); }
    return 0;
}
uint8_t poll_mag(void) {
    if (IMU.magneticFieldAvailable()) { IMU.readMagneticField(data[6], data[7], data[8]); }
    return 0;
}
uint8_t poll_HTS(void) {
    data[9] = HS300x.readTemperature();
    data[10] = HS300x.readHumidity();
    return 0;
}
uint8_t poll_BARO(void) {
    data[11] = BARO.readPressure();
    return 0;
}
uint8_t poll_APDS_color(void) {
    int temp_data[4];
    if (APDS.colorAvailable()) {
        APDS.readColor(temp_data[0], temp_data[1], temp_data[2], temp_data[3]);
        data[12] = temp_data[0]; data[13] = temp_data[1];
        data[14] = temp_data[2]; data[15] = temp_data[3];
    }
    return 0;
}
uint8_t poll_APDS_proximity(void) {
    if (APDS.proximityAvailable()) { data[16] = (float)APDS.readProximity(); }
    return 0;
}
uint8_t poll_APDS_gesture(void) {
    if (APDS.gestureAvailable()) { data[17] = (float)APDS.readGesture(); }
    return 0;
}
