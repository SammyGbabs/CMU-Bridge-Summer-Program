# SafeSeizure

**A low-cost wearable seizure-alert system: a TinyML wristband, a caregiver mobile app, and a doctor web dashboard.**

> ⚠️ **SafeSeizure is a proof-of-concept, not a certified medical device.** It must not be relied on as the only way to detect or respond to seizures. All patient data in this repository is synthetic.

Built during the CMU Bridge Summer Program.

---

## Table of contents

1. [How it works](#how-it-works)
2. [Repository layout](#repository-layout)
3. [System architecture](#system-architecture)
4. [Wearable firmware](#1-wearable-firmware-safe_seizure_firmware)
5. [Caregiver mobile app](#2-caregiver-mobile-app-safe_seizure_mobile)
6. [Doctor web dashboard](#3-doctor-web-dashboard-safe_seizure_web)
7. [BLE contract](#ble-contract)
8. [End-to-end demo](#end-to-end-demo)
9. [Data and privacy](#data-and-privacy)
10. [Limitations and roadmap](#limitations-and-roadmap)

---

## How it works

1. The patient wears an **Arduino Nano 33 BLE Sense** running an **Edge Impulse** model. The model classifies 2-second windows of motion data as `Seizure` or normal activity.
2. When the model's seizure confidence passes a threshold, the device enters a **SUSPECTED** state and notifies the paired phone over **Bluetooth Low Energy**.
3. The **caregiver app** vibrates and shows a **Cancel** button. If no one cancels within 10 seconds, the device escalates to a latched **ALARM**, and the app plays an alarm sound until a caregiver dismisses it.
4. The app records seizure events and live sensor readings to **Supabase**.
5. The **doctor dashboard** reads the same data to show alerts, seizure history, patients, devices, messages and appointments.

---

## Repository layout

```
CMU-Bridge-Summer-Program/
├── safe_seizure_firmware/          # Wearable firmware (Arduino + Edge Impulse)
│   └── SafeSeizure_Fusion/
│       └── SafeSeizure_Fusion.ino  # Sensor fusion inference, BLE, LED, state machine
│
├── safe_seizure_mobile/            # Flutter caregiver app (iOS / Android)
│   ├── lib/
│   │   ├── screens/                # splash, onboarding, auth, home, device, alerts, diary, profile, emergency_contact
│   │   ├── services/               # BLE connection, Supabase repositories, event/reading recorders
│   │   ├── models/                 # SeizureEvent, SensorReading, DeviceStatus, CaregiverLink
│   │   ├── widgets/                # Shared UI components
│   │   └── theme/                  # Design tokens
│   ├── assets/                     # Images, onboarding video, alert sounds
│   ├── supabase/migrations/        # SQL for the app's tables
│   └── .env.example                # Supabase config template
│
├── safe_seizure_web/               # Next.js doctor dashboard
│   ├── app/                        # Routes: dashboard, patients, alerts, seizures, messages, appointments, settings
│   ├── components/                 # UI components
│   ├── lib/supabase/               # Supabase client and data-access modules
│   └── supabase/migrations/        # SQL for the dashboard's tables
│
└── README.md
```

---

## System architecture

```
 ┌──────────────────────────┐        BLE         ┌──────────────────────────┐
 │  Wearable                │  notify: state,    │  Caregiver app (Flutter) │
 │  Nano 33 BLE Sense       │  motion, rotation  │                          │
 │                          │ ─────────────────► │  • live monitoring       │
 │  IMU ─► Edge Impulse     │                    │  • suspected / alarm UI  │
 │         classifier       │ ◄───────────────── │  • seizure diary         │
 │  ─► state machine        │  write 0:          │                          │
 │  ─► RGB LED              │  cancel / dismiss  └────────────┬─────────────┘
 └──────────────────────────┘                                 │ HTTPS
                                                              ▼
                                               ┌──────────────────────────┐
                                               │  Supabase (Postgres +    │
                                               │  Auth + Row Level        │
                                               │  Security)               │
                                               └────────────┬─────────────┘
                                                            │ HTTPS
                                                            ▼
                                               ┌──────────────────────────┐
                                               │  Doctor dashboard        │
                                               │  (Next.js)               │
                                               └──────────────────────────┘
```

---

## 1. Wearable firmware (`safe_seizure_firmware/`)

### Hardware

| Part | Notes |
|---|---|
| Arduino Nano 33 BLE Sense (Rev2) | BMI270/BMM150 IMU, LPS22HB barometer, HS300x temp/humidity, APDS9960 light/proximity |
| USB power bank or LiPo | The sketch runs untethered; it does not wait for the Serial Monitor |
| Wrist strap or enclosure | Wear the board firmly so it picks up limb motion |

### What the sketch does

`SafeSeizure_Fusion.ino` is based on Edge Impulse's sensor-fusion example. The original sampling and inference code is unchanged so predictions match what the model was trained on. The accelerometer is scaled to m/s², and the axis order comes from the model. SafeSeizure additions are marked with `// === SAFESEIZURE ===` comments:

- **Sensor fusion sampling.** The sketch reads whichever axes the model needs (`EI_CLASSIFIER_FUSION_AXES_STRING`) into one inference window, roughly every 2 s.
- **Classification.** It runs `run_classifier()` and reads the confidence for the `Seizure` label.
- **Live metrics.** Each window it publishes:
  - *motion intensity*: |acceleration| − 9.81 m/s², clamped at 0
  - *rotation activity*: |gyroscope| in °/s
- **State machine.** See the next section.
- **BLE peripheral.** It advertises as `SafeSeizure` and calls `BLE.poll()` on every sample tick so the phone's GATT operations don't time out during a window.
- **RGB status LED.** The LED shows the device state.

### State machine

```
              confidence ≥ 0.60 for N windows
 MONITORING ─────────────────────────────────► SUSPECTED ── 10 s, no cancel ──► ALARM (latched)
     ▲                                             │                               │
     │        phone writes 0 (Cancel)              │                               │
     ├─────────────────────────────────────────────┤                               │
     │        motion returns to normal             │                               │
     ├─────────────────────────────────────────────┘                               │
     │                     phone writes 0 (Dismiss)                                │
     └─────────────────────────────────────────────────────────────────────────────┘
```

- **ALARM is latched.** Stillness after a seizure (the post-ictal phase) does **not** clear the alarm. Only a Dismiss from the phone clears it.
- **Cancel comes from the phone, not the device (v4 change).** Earlier versions used a physical tap on the board to cancel. Shaking during a seizure was easily mistaken for a tap, so cancelling moved to the app.

### LED colours

| Colour | Meaning |
|---|---|
| Blue | Booting, or monitoring with no phone connected |
| Green | Monitoring, phone connected |
| Flashing yellow | Suspected: waiting for Cancel |
| Solid red | Alarm (latched) |
| Fast red blink | BLE failed to start (fatal) |

### Tunables

These are at the top of the sketch:

| Constant | Default | Purpose |
|---|---|---|
| `SEIZURE_THRESHOLD` | `0.60` | Confidence a window needs to count as a seizure hit |
| `CONSECUTIVE_HITS_TO_SUSPECT` | `1` | Hits in a row before SUSPECTED. **Set to 2–3 for demos**; 1 was meant only for solo testing |
| `CANCEL_WINDOW_MS` | `10000` | How long the caregiver has to press Cancel |
| `SEIZURE_LABEL` | `"Seizure"` | Must match the label name in the Edge Impulse project |

### Building and flashing

1. Install the **Arduino IDE 2.x**.
2. In **Boards Manager**, install **Arduino Mbed OS Nano Boards**.
3. In **Library Manager**, install:
   - `ArduinoBLE`
   - `Arduino_BMI270_BMM150`
   - `Arduino_LPS22HB`
   - `Arduino_HS300x`
   - `Arduino_APDS9960`
4. In Edge Impulse, open the project and go to **Deployment → Arduino library**. Build it, then use **Sketch → Include Library → Add .ZIP Library** to add the downloaded ZIP. It provides `Epileptic_Seizure_inferencing.h`.
   *The exported library is not committed to this repository because it is large and can be rebuilt from the Edge Impulse project.*
5. Open `safe_seizure_firmware/SafeSeizure_Fusion/SafeSeizure_Fusion.ino`, select **Arduino Nano 33 BLE**, and upload. The first compile takes several minutes.
6. Optionally, open the Serial Monitor at **115200 baud** to see a line for each window:
   ```
   Seizure: 0.812 | |a|: 14.2 | motion: 4.4 | rot: 210.5 | streak: 1 | SUSPECTED
   ```

---

## 2. Caregiver mobile app (`safe_seizure_mobile/`)

This is a Flutter app for the patient's caregiver.

### Features

- Onboarding, sign-up and login with Supabase Auth
- Scanning for and pairing with the wearable over BLE, filtered by the SafeSeizure service UUID
- Live monitoring on the home and device screens, with motion and rotation charts and connection status
- **Suspected alert screen**: vibrates, shows a countdown and a **Cancel** button that writes `0` to the device
- **Alarm screen**: plays an emergency sound, with a **Dismiss** button that writes `0` to the device
- Seizure diary and alert history, stored in Supabase
- Emergency contacts, caregiver–patient links, and the caregiver's profile

### Main packages

`flutter_blue_plus`, `supabase_flutter`, `flutter_dotenv`, `permission_handler`, `vibration`, `audioplayers`, `fl_chart`, `video_player`, `flutter_svg`.

### Setup

```bash
cd safe_seizure_mobile
cp .env.example .env          # then fill in SUPABASE_URL and SUPABASE_ANON_KEY
flutter pub get
flutter run                   # use a physical device: BLE does not work in simulators
```

Apply the SQL files in `safe_seizure_mobile/supabase/migrations/` in numeric order. Use the Supabase SQL editor or `supabase db push`. They create these tables:

| Table | Purpose |
|---|---|
| `profiles` | User profile and role (`user` or `caregiver`) |
| `seizure_events` | Suspected and alarm events reported by the device |
| `sensor_readings` | Motion intensity and rotation activity samples |
| `caregiver_links` | Which caregivers follow which patient |
| `device_status` | Last known device connection status |

**Permissions.** The app needs Bluetooth access, plus Location on Android 11 and earlier, for BLE scanning. On iOS the Bluetooth usage descriptions are already set in `ios/Runner/Info.plist`.

---

## 3. Doctor web dashboard (`safe_seizure_web/`)

This is a Next.js 16, TypeScript and Tailwind CSS v4 dashboard for clinicians.

### Pages

| Route | Purpose |
|---|---|
| `/` | Login |
| `/dashboard` | Overview: active alerts, online devices, upcoming appointments, unread messages |
| `/patients`, `/patients/[id]` | Patient list with risk level, status and adherence; patient detail page |
| `/alerts` | Active, acknowledged and resolved alerts |
| `/seizures` | Seizure records with filters, analytics and CSV export |
| `/messages` | Messages with patients and caregivers |
| `/appointments` | Appointment scheduling |
| `/settings` | Doctor and facility settings |
| `/api/geocode` | Server-side geocoding for event locations |

### Setup

```bash
cd safe_seizure_web
pnpm install
```

Create `safe_seizure_web/.env.local`. This file is gitignored.

```
NEXT_PUBLIC_SUPABASE_URL=https://your-project-ref.supabase.co
NEXT_PUBLIC_SUPABASE_ANON_KEY=your-anon-public-key
```

Then:

```bash
pnpm dev                      # http://localhost:3000
pnpm build && pnpm start      # production build
```

Apply the SQL files in `safe_seizure_web/supabase/migrations/` in order. They create `doctors`, `patients`, `devices`, `seizure_events`, `alerts`, `appointments`, `conversations`, `messages` and `device_inventory`.

More detail is in [safe_seizure_web/README.md](safe_seizure_web/README.md), [QUICKSTART.md](safe_seizure_web/QUICKSTART.md) and [PAGES_INDEX.md](safe_seizure_web/PAGES_INDEX.md).

---

## BLE contract

The firmware and the mobile app must agree on these values. If you change one side, change the other: the firmware in `SafeSeizure_Fusion.ino` and the app in `lib/services/ble_connection_service.dart`.

| Item | UUID | Type | Properties |
|---|---|---|---|
| Service | `19B10000-E8F2-537E-4F6C-D104768A1214` | — | advertised |
| Alarm state | `19B10001-E8F2-537E-4F6C-D104768A1214` | `uint8` | read / notify / write |
| Motion intensity | `19B10002-E8F2-537E-4F6C-D104768A1214` | `float32` LE (m/s²) | read / notify |
| Rotation activity | `19B10003-E8F2-537E-4F6C-D104768A1214` | `float32` LE (°/s) | read / notify |

**Alarm state values**

| Direction | Value | Meaning |
|---|---|---|
| device → phone | `0` | Normal monitoring |
| device → phone | `2` | Suspected: phone vibrates and shows Cancel |
| device → phone | `1` | Alarm (latched): phone plays the full alarm |
| phone → device | `0` | Cancel during SUSPECTED, or Dismiss during ALARM. The device's current state decides which |

Advertised local name: `SafeSeizure`.

---

## End-to-end demo

1. Flash the firmware and power the board from a power bank. The LED turns **blue**.
2. Open the mobile app, sign in, and pair from the Device screen. The LED turns **green**, and the motion and rotation charts start updating.
3. Simulate a seizure by shaking the wearable vigorously and rhythmically. The LED **flashes yellow**, and the phone vibrates and shows the suspected screen.
4. Either:
   - press **Cancel** on the phone. The device returns to monitoring, or
   - wait 10 s. The LED turns **solid red**, and the phone plays the alarm.
5. Press **Dismiss** on the phone. The device resumes monitoring.
6. Open the doctor dashboard. The event appears under **Alerts** and **Seizures**.

---

## Data and privacy

SafeSeizure handles health data for a vulnerable population. Follow these rules (see also [safe_seizure_mobile/Claude.md](safe_seizure_mobile/Claude.md)):

- **Use synthetic data only.** Never commit real patient names, seizure logs, locations or medical notes.
- **Never commit secrets.** Supabase keys and Edge Impulse keys belong in `.env` or `.env.local`, which are gitignored. Only commit `.env.example` templates.
- **Location is opt-in and can be revoked.** It is never tracked by default.
- **Don't put personal health information in logs.** Log event types and timestamps only.
- **Restrict access to patient data.** Every endpoint and table that holds patient data requires authentication, role-based access, and Supabase Row Level Security.
- Data protection follows Rwanda's **Law No. 058/2021** on the protection of personal data and privacy.

---

## Limitations and roadmap

- The model was trained on **simulated** seizure motion. It has not been validated on clinical data. Expect false positives from vigorous activity and false negatives for non-motor seizures.
- The alarm reaches the caregiver only while the phone is within BLE range and the app is running.
- `CONSECUTIVE_HITS_TO_SUSPECT = 1` is very sensitive. Raise it for real use.
- The device does not report battery level yet.

**Next steps:** push notifications to remote caregivers, real-time dashboard updates through Supabase Realtime, battery reporting over BLE, a 3D-printed enclosure, clinical data collection with ethics approval, and localisation (English, Kinyarwanda, French).

---

## Team

Built for the **CMU Bridge Summer Program**.
