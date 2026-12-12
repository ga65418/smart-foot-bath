#include <Arduino.h>
#include <Wire.h>
#include <sys/time.h>
#include <EEPROM.h>
#include <math.h>
#include <stddef.h>
#include <initializer_list>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>

// Raspberry Pi Pico GPIO numbers.
constexpr uint8_t HEATER = 23;
constexpr uint8_t ENCODER_L_A = 19, ENCODER_L_B = 18;
constexpr uint8_t ENCODER_R_A = 17, ENCODER_R_B = 16;
constexpr uint8_t MOTOR_EN = 27;
constexpr uint8_t STEP_L = 25, DIR_L = 26, STEP_R = 14, DIR_R = 13;
constexpr uint8_t LCD_ADDR = 0x27, SENSOR_ADDR = 0x48;
constexpr int CAPACITY = 240;
constexpr int STEPS_PER_TICK = 10;
constexpr uint32_t SAMPLE_MS = 180;
constexpr uint32_t STEP_US = 14000;
constexpr float DISTANCE_PER_TICK = 0.010f;
constexpr float WHEEL_TRACK = 0.18f;
constexpr uint32_t ROUTE_MAGIC = 0x46425431;
constexpr int FLASH_SIZE = 1024;

struct Button {
  uint8_t pin;
  volatile bool pendingPress = false;
  uint32_t lastPress = 0;
  explicit Button(uint8_t number) : pin(number) {}
  void begin(void (*onFalling)()) {
    pinMode(pin, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(pin), onFalling, FALLING);
  }
  bool pressed(uint32_t now) {
    noInterrupts();
    const bool edge = pendingPress;
    pendingPress = false;
    interrupts();
    if (!edge || now - lastPress < 35) return false;
    lastPress = now;
    return true;
  }
};

struct Segment { int16_t left, right; };
struct Route {
  uint32_t magic;
  uint16_t count;
  uint16_t reserved;
  Segment segments[CAPACITY];
  uint32_t checksum;
};
static_assert(sizeof(Route) <= FLASH_SIZE, "Route exceeds EEPROM space");

Button recordButton(32), playButton(33), minusButton(4), plusButton(5);
Route savedRoute = {};
Route pendingRoute = {};
volatile long leftTicks = 0, rightTicks = 0;
long previousLeft = 0, previousRight = 0;
enum Mode { Idle, Recording, Ready, Playing, Done, Stopped, Full };
Mode mode = Idle;
float x = 0, y = 0, heading = 0;
int target = 40, water = -1;
bool heating = false;
uint32_t nextSample = 0, nextTemperature = 0, nextDisplay = 0;
int segmentIndex = 0, stepIndex = 0, pulseCount = 0;
int leftSteps = 0, rightSteps = 0, leftError = 0, rightError = 0;
int emittedLeft = 0, emittedRight = 0;
uint32_t lastPulse = 0;
char rendered[4][21] = {};

void recordPressed() { recordButton.pendingPress = true; }
void playPressed() { playButton.pendingPress = true; }
void minusPressed() { minusButton.pendingPress = true; }
void plusPressed() { plusButton.pendingPress = true; }

void leftEncoder() { leftTicks += digitalRead(ENCODER_L_B) ? 1 : -1; }
void rightEncoder() { rightTicks += digitalRead(ENCODER_R_B) ? 1 : -1; }

void lcdNibble(uint8_t value) {
  Wire.write(value | 0x08);
  Wire.write(value | 0x0c);
  Wire.write(value | 0x08);
}

void lcdInitNibble(uint8_t value) {
  Wire.beginTransmission(LCD_ADDR);
  lcdNibble(value);
  Wire.endTransmission();
}

void lcdByte(uint8_t value, bool data) {
  const uint8_t rs = data ? 1 : 0;
  Wire.beginTransmission(LCD_ADDR);
  lcdNibble((value & 0xf0) | rs);
  lcdNibble((value << 4) | rs);
  Wire.endTransmission();
}

void lcdBegin() {
  delay(50);
  lcdInitNibble(0x30);
  delay(5);
  lcdInitNibble(0x30);
  delay(1);
  lcdInitNibble(0x30);
  lcdInitNibble(0x20);
  lcdByte(0x28, false);
  lcdByte(0x0c, false);
  lcdByte(0x06, false);
  lcdByte(0x01, false);
  delay(3);
}

const char *modeName() {
  switch (mode) {
    case Recording: return "REC";
    case Ready: return "READY";
    case Playing: return "PLAY";
    case Done: return "DONE";
    case Stopped: return "STOP";
    case Full: return "FULL";
    default: return "IDLE";
  }
}

// Update only changed characters to keep motor and inputs responsive.
void lcdLine(uint8_t row, const char *text) {
  const uint8_t address[] = {0, 0x40, 0x14, 0x54};
  char padded[21];
  snprintf(padded, sizeof(padded), "%-20.20s", text);
  int previousColumn = -2;
  for (uint8_t column = 0; column < 20; ++column) {
    if (rendered[row][column] == padded[column]) continue;
    if (column != previousColumn + 1) lcdByte(0x80 | (address[row] + column), false);
    lcdByte(padded[column], true);
    rendered[row][column] = padded[column];
    previousColumn = column;
  }
}

void refreshDisplay() {
  char text[40];
  if (water < 0) snprintf(text, sizeof(text), "WATER --.-  SET %dC", target);
  else snprintf(text, sizeof(text), "WATER %d.%d  SET %dC", water / 10, water % 10, target);
  lcdLine(0, text);
  const int count = mode == Recording ? pendingRoute.count : savedRoute.count;
  snprintf(text, sizeof(text), "%-9s %s %03d", water < 0 ? "TEMP ERR" : heating ? "HEAT ON" : "HEAT OFF", modeName(), count);
  lcdLine(1, text);
  snprintf(text, sizeof(text), "X%+.2f Y%+.2f m", x, y);
  lcdLine(2, text);
  if (mode == Idle) lcdLine(3, "REC: teach a route");
  else {
    snprintf(text, sizeof(text), "DIR %+04d deg", (int)roundf(heading * 180.0f / PI));
    lcdLine(3, text);
  }
}

void temperatureControl() {
  const bool sensorWasValid = water >= 0;
  water = -1;
  if (Wire.requestFrom(SENSOR_ADDR, (uint8_t)2) == 2) {
    const int high = Wire.read();
    const int low = Wire.read();
    const int sample = (high << 8) | low;
    if (sample >= 0 && sample <= 900) water = sample;
  }
  const bool wasHeating = heating;
  if (water < 0 || water >= target * 10 || water >= 450) heating = false;
  else if (water <= target * 10 - 5) heating = true;
  digitalWrite(HEATER, heating);
  if (water < 0 && sensorWasValid) Serial.println("TEMP SENSOR ERROR: heater disabled");
  if (water >= 0 && heating != wasHeating) {
    Serial.printf("HEATER %s at %d.%d C (set %d C)\n", heating ? "ON" : "OFF", water / 10, water < 0 ? 0 : water % 10, target);
  }
}

void updatePose(float left, float right) {
  const float travel = (left + right) * 0.5f * DISTANCE_PER_TICK;
  const float turn = (right - left) * DISTANCE_PER_TICK / WHEEL_TRACK;
  // Integrate a constant-curvature arc for a pair of wheel increments.
  const float halfTurn = turn * 0.5f;
  const float chord = fabsf(halfTurn) < 0.0001f ? travel : travel * sinf(halfTurn) / halfTurn;
  x += chord * cosf(heading + halfTurn);
  y += chord * sinf(heading + halfTurn);
  heading = remainderf(heading + turn, 2.0f * PI);
}

uint32_t routeChecksum(const Route &route) {
  uint32_t hash = 2166136261u;
  const auto *bytes = reinterpret_cast<const uint8_t *>(&route);
  for (size_t i = 0; i < offsetof(Route, checksum); ++i) hash = (hash ^ bytes[i]) * 16777619u;
  return hash;
}

void loadRoute() {
  EEPROM.begin(FLASH_SIZE);
  EEPROM.get(0, savedRoute);
  if (savedRoute.magic != ROUTE_MAGIC || savedRoute.count == 0 ||
      savedRoute.count > CAPACITY || savedRoute.checksum != routeChecksum(savedRoute)) {
    savedRoute = {};
  } else mode = Ready;
}

void finishRecording(bool full) {
  if (!pendingRoute.count) {
    mode = savedRoute.count ? Ready : Idle;
    Serial.println("REC EMPTY");
    return;
  }
  pendingRoute.magic = ROUTE_MAGIC;
  pendingRoute.checksum = routeChecksum(pendingRoute);
  savedRoute = pendingRoute;
  EEPROM.put(0, savedRoute);
  const bool stored = EEPROM.commit();
  mode = full ? Full : Ready;
  Serial.printf("REC %s: %u segments, X=%.3f Y=%.3f yaw=%.1f (%s)\n", full ? "FULL" : "SAVED", savedRoute.count, x, y, heading * 180.0f / PI, stored ? "flash saved" : "RAM only");
}

void captureSample() {
  noInterrupts();
  const long left = leftTicks, right = rightTicks;
  interrupts();
  const int dl = left - previousLeft, dr = right - previousRight;
  previousLeft = left;
  previousRight = right;
  if (!dl && !dr) return;
  if (pendingRoute.count == CAPACITY || abs(dl) > 1000 || abs(dr) > 1000) {
    finishRecording(true);
    return;
  }
  pendingRoute.segments[pendingRoute.count++] = {(int16_t)dl, (int16_t)dr};
  updatePose(dl, dr);
  Serial.printf("REC %03u L%+d R%+d\n", pendingRoute.count, dl, dr);
}

void toggleRecording(uint32_t now) {
  if (mode == Playing) return;
  if (mode == Recording) {
    captureSample();
    if (mode == Recording) finishRecording(false);
    return;
  }
  pendingRoute = {};
  x = y = heading = 0;
  noInterrupts();
  previousLeft = leftTicks;
  previousRight = rightTicks;
  interrupts();
  nextSample = now + SAMPLE_MS;
  mode = Recording;
  Serial.println("REC START: hand-push from the start position");
}

void prepareSegment() {
  const Segment &segment = savedRoute.segments[segmentIndex];
  leftSteps = abs(segment.left) * STEPS_PER_TICK;
  rightSteps = abs(segment.right) * STEPS_PER_TICK;
  pulseCount = max(leftSteps, rightSteps);
  stepIndex = leftError = rightError = emittedLeft = emittedRight = 0;
  digitalWrite(DIR_L, segment.left > 0);
  digitalWrite(DIR_R, segment.right > 0);
  lastPulse = micros();
  Serial.printf("PLAY %03d L%+d R%+d\n", segmentIndex + 1, segment.left, segment.right);
}

void togglePlayback() {
  if (mode == Playing) {
    const Segment &segment = savedRoute.segments[segmentIndex];
    updatePose(copysignf(emittedLeft / (float)STEPS_PER_TICK, segment.left),
               copysignf(emittedRight / (float)STEPS_PER_TICK, segment.right));
    digitalWrite(MOTOR_EN, HIGH);
    mode = Stopped;
    Serial.println("PLAY STOPPED");
    return;
  }
  if (mode == Recording || !savedRoute.count) return;
  x = y = heading = 0;
  segmentIndex = 0;
  digitalWrite(MOTOR_EN, LOW);
  mode = Playing;
  Serial.println("PLAY START: same route origin and heading assumed");
  prepareSegment();
}

void playbackStep() {
  const uint32_t now = micros();
  if (now - lastPulse < STEP_US) return;
  lastPulse = now;
  leftError += leftSteps;
  rightError += rightSteps;
  const bool pulseLeft = leftError >= pulseCount;
  const bool pulseRight = rightError >= pulseCount;
  if (pulseLeft) {
    leftError -= pulseCount;
    ++emittedLeft;
    digitalWrite(STEP_L, HIGH);
  }
  if (pulseRight) {
    rightError -= pulseCount;
    ++emittedRight;
    digitalWrite(STEP_R, HIGH);
  }
  delayMicroseconds(4);
  digitalWrite(STEP_L, LOW);
  digitalWrite(STEP_R, LOW);
  if (++stepIndex < pulseCount) return;
  const Segment &segment = savedRoute.segments[segmentIndex];
  updatePose(segment.left, segment.right);
  if (++segmentIndex < savedRoute.count) prepareSegment();
  else {
    digitalWrite(MOTOR_EN, HIGH);
    mode = Done;
    Serial.printf("PLAY DONE: %d segments, X=%.3f Y=%.3f yaw=%.1f\n", segmentIndex, x, y, heading * 180.0f / PI);
  }
}

// Pair after startup with LINK <session code> in the Wokwi serial monitor.
// This short-lived pairing code can only write simulator data to the relay.
constexpr uint32_t TELEMETRY_INTERVAL_MS = 1800;
constexpr char ACTIVE_RELAY[] = "https://273baaeff3aeb7e2-117-12-114-11.serveousercontent.com/ingest";
constexpr char DEMO_SESSION[] = "727fcf9e130abd465679af2f9aae9c39515b178ff2c94878";  // 演示：直接绑定看板会话码
constexpr char RELAY_TRUST_ROOTS[] = R"PEM(
-----BEGIN CERTIFICATE-----
MIIDrzCCApegAwIBAgIQCDvgVpBCRrGhdWrJWZHHSjANBgkqhkiG9w0BAQUFADBhMQswCQYD
VQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3d3cuZGlnaWNlcnQu
Y29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBDQTAeFw0wNjExMTAwMDAwMDBa
Fw0zMTExMTAwMDAwMDBaMGExCzAJBgNVBAYTAlVTMRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMx
GTAXBgNVBAsTEHd3dy5kaWdpY2VydC5jb20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBS
b290IENBMIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA4jvhEXLeqKTTo1eqUKKP
C3eQyaKl7hLOllsBCSDMAZOnTjC3U/dDxGkAV53ijSLdhwZAAIEJzs4bg7/fzTtxRuLWZscF
s3YnFo97nh6Vfe63SKMI2tavegw5BmV/Sl0fvBf4q77uKNd0f3p4mVmFaG5cIzJLv07A6Fpt
43C/dxC//AH2hdmoRBBYMql1GNXRor5H4idq9Joz+EkIYIvUX7Q6hL+hqkpMfT7PT19sdl6g
SzeRntwi5m3OFBqOasv+zbMUZBfHWymeMr/y7vrTC0LUq7dBMtoM1O/4gdW7jVg/tRvoSSii
cNoxBN33shbyTApOB6jtSj1etX+jkMOvJwIDAQABo2MwYTAOBgNVHQ8BAf8EBAMCAYYwDwYD
VR0TAQH/BAUwAwEB/zAdBgNVHQ4EFgQUA95QNVbRTLtm8KPiGxvDl7I90VUwHwYDVR0jBBgw
FoAUA95QNVbRTLtm8KPiGxvDl7I90VUwDQYJKoZIhvcNAQEFBQADggEBAMucN6pIExIK+t1E
nE9SsPTfrgT1eXkIoyQY/EsrhMAtudXH/vTBH1jLuG2cenTnmCmrEbXjcKChzUyImZOMkXDi
qw8cvpOp/2PV5Adg06O/nVsJ8dWO41P0jmP6P6fbtGbfYmbW0W5BjfIttep3Sp+dWOIrWcBA
I+0tKIJFPnlUkiaY4IBIqDfv8NZ5YBberOgOzW6sRBc4L0na4UU+Krk2U886UAb3LujEV0ls
YSEY1QSteDwsOoBrp+uvFRTp2InBuThs4pFsiv9kuXclVzDAGySj4dzp30d8tbQkCAUw7C29
C79Fv1C5qfPrmAESrciIxpg0X40KPMbp1ZWVbd4=
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIIDXzCCAkegAwIBAgILBAAAAAABIVhTCKIwDQYJKoZIhvcNAQELBQAwTDEgMB4GA1UECxMX
R2xvYmFsU2lnbiBSb290IENBIC0gUjMxEzARBgNVBAoTCkdsb2JhbFNpZ24xEzARBgNVBAMT
Ckdsb2JhbFNpZ24wHhcNMDkwMzE4MTAwMDAwWhcNMjkwMzE4MTAwMDAwWjBMMSAwHgYDVQQL
ExdHbG9iYWxTaWduIFJvb3QgQ0EgLSBSMzETMBEGA1UEChMKR2xvYmFsU2lnbjETMBEGA1UE
AxMKR2xvYmFsU2lnbjCCASIwDQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEBAMwldpB5Bngi
FvXAg7aEyiie/QV2EcWtiHL8RgJDx7KKnQRfJMsuS+FggkbhUqsMgUdwbN1k0ev1LKMPgj0M
K66X17YUhhB5uzsTgHeMCOFJ0mpiLx9e+pZo34knlTifBtc+ycsmWQ1z3rDI6SYOgxXG71uL
0gRgykmmKPZpO/bLyCiR5Z2KYVc3rHQU3HTgOu5yLy6c+9C7v/U9AOEGM+iCK65TpjoWc4zd
QQ4gOsC0p6Hpsk+QLjJg6VfLuQSSaGjlOCZgdbKfd/+RFO+uIEn8rUAVSNECMWEZXriX7613
t2Saer9fwRPvm2L7DWzgVGkWqQPabumDk3F2xmmFghcCAwEAAaNCMEAwDgYDVR0PAQH/BAQD
AgEGMA8GA1UdEwEB/wQFMAMBAf8wHQYDVR0OBBYEFI/wS3+oLkUkrk1Q+mOai97i3Ru8MA0G
CSqGSIb3DQEBCwUAA4IBAQBLQNvAUKr+yAzv95ZURUm7lgAJQayzE4aGKAczymvmdLm6AC2u
pArT9fHxD4q/c2dKg8dEe3jgr25sbwMpjjM5RcOO5LlXbKr8EpbsU8Yt5CRsuZRj+9xTaGdW
PoO4zzUhw8lo/s7awlOqzJCK6fBdRoyV3XpYKBovHd7NADdBj+1EbddTKJd+82cEHhXXipa0
095MJ6RMG3NzdvQXmcIfeg7jLQitChws/zyrVQ4PkX4268NXSb7hLi18YIvDQVETI53O9zJr
lAGomecsMx86OyXShkDOOyyGeMlhLxS67ttVb9+E7gUJTb0o2HLO02JQZR7rkpeDMdmztcpH
WD9f
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIIDjjCCAnagAwIBAgIQAzrx5qcRqaC7KGSxHQn65TANBgkqhkiG9w0BAQsFADBhMQswCQYD
VQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3d3cuZGlnaWNlcnQu
Y29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBHMjAeFw0xMzA4MDExMjAwMDBa
Fw0zODAxMTUxMjAwMDBaMGExCzAJBgNVBAYTAlVTMRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMx
GTAXBgNVBAsTEHd3dy5kaWdpY2VydC5jb20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBS
b290IEcyMIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuzfNNNx7a8myaJCtSnX/
RrohCgiN9RlUyfuI2/Ou8jqJkTx65qsGGmvPrC3oXgkkRLpimn7Wo6h+4FR1IAWsULecYxps
MNzaHxmx1x7e/dfgy5SDN67sH0NO3Xss0r0upS/kqbitOtSZpLYl6ZtrAGCSYP9PIUkY92eQ
q2EGnI/yuum06ZIya7XzV+hdG82MHauVBJVJ8zUtluNJbd134/tJS7SsVQepj5WztCO7TG1F
8PapspUwtP1MVYwnSlcUfIKdzXOS0xZKBgyMUNGPHgm+F6HmIcr9g+UQvIOlCsRnKPZzFBQ9
RnbDhxSJITRNrw9FDKZJobq7nMWxM4MphQIDAQABo0IwQDAPBgNVHRMBAf8EBTADAQH/MA4G
A1UdDwEB/wQEAwIBhjAdBgNVHQ4EFgQUTiJUIBiV5uNu5g/6+rkS7QYXjzkwDQYJKoZIhvcN
AQELBQADggEBAGBnKJRvDkhj6zHd6mcY1Yl9PMWLSn/pvtsrF9+wX3N3KjITOYFnQoQj8kVn
NeyIv/iPsGEMNKSuIEyExtv4NeF22d+mQrvHRAiGfzZ0JFrabA0UWTW98kndth/Jsw1HKj2Z
L7tcu7XUIOGZX1NGFdtom/DzMNU+MeKNhJ7jitralj41E6Vf8PlwUHBHQRFXGU7Aj64GxJUT
Fy8bJZ918rGOmaFvE7FBcf6IKshPECBV1/MUReXgRPTqh5Uykw7+U0b6LJ3/iyK5S9kJRaTe
pLiaWN0bfVKfjllDiIGknibVb63dDcY3fe0Dkhvld1927jyNxF1WW6LZZm6zNTflMrY=
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIICPzCCAcWgAwIBAgIQBVVWvPJepDU1w6QP1atFcjAKBggqhkjOPQQDAzBhMQswCQYDVQQG
EwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3d3cuZGlnaWNlcnQuY29t
MSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBHMzAeFw0xMzA4MDExMjAwMDBaFw0z
ODAxMTUxMjAwMDBaMGExCzAJBgNVBAYTAlVTMRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAX
BgNVBAsTEHd3dy5kaWdpY2VydC5jb20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290
IEczMHYwEAYHKoZIzj0CAQYFK4EEACIDYgAE3afZu4q4C/sLfyHS8L6+c/MzXRq8NOrexpu8
0JX28MzQC7phW1FGfp4tn+6OYwwX7Adw9c+ELkCDnOg/QW07rdOkFFk2eJ0DQ+4QE2xy3q6I
p6FrtUPOZ9wj/wMco+I+o0IwQDAPBgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIBhjAd
BgNVHQ4EFgQUs9tIpPmhxdiuNkHMEWNpYim8S8YwCgYIKoZIzj0EAwMDaAAwZQIxAK288mw/
EkrRLTnDCgmXc/SINoyIJ7vmiI1Qhadj+Z4y3maTD/HMsQmP3Wyr+mt/oAIwOWZbwmSNuJ5Q
3KjVSaLtx9zRSX8XAbjIho9OjIgrqJqpisXRAL34VOKa5Vt8sycX
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAwTzELMAkG
A1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2VhcmNoIEdyb3VwMRUw
EwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4WhcNMzUwNjA0MTEwNDM4WjBP
MQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3Jv
dXAxFTATBgNVBAMTDElTUkcgUm9vdCBYMTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoC
ggIBAK3oJHP0FDfzm54rVygch77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj
/RQSa78f0uoxmyF+0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7i
S4+3mX6UA5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW
T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyHB5T0Y3Hs
LuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UCB5iPNgiV5+I3lg02
dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUvKBds0pjBqAlkd25HN7rOrFle
aJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWnOlFuhjuefXKnEgV4We0+UXgVCwOPjdAv
BbI+e0ocS3MFEvzG6uBQE3xDk3SzynTnjh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymC
zLq9gwQbooMDQaHWBfEbwrbwqHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC
1CLQJ13hef4Y53CIrU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIB
BjAPBgNVHRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq
hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZLubhzEFnT
IZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ3BebYhtF8GaV0nxv
wuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KKNFtY2PwByVS5uCbMiogziUwt
hDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5ORAzI4JMPJ+GslWYHb4phowim57iaztX
OoJwTdwJx4nLCgdNbOhdjsnvzqvHu7UrTkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIu
vtd7u+Nxe5AW0wdeRlN8NwdCjNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1N
bdWhscdCb+ZAJzVcoyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4k
qKOJ2qxq4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA
mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57demyPxgcY
xn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIIFgzCCA2ugAwIBAgIORea7A4Mzw4VlSOb/RVEwDQYJKoZIhvcNAQEMBQAwTDEgMB4GA1UE
CxMXR2xvYmFsU2lnbiBSb290IENBIC0gUjYxEzARBgNVBAoTCkdsb2JhbFNpZ24xEzARBgNV
BAMTCkdsb2JhbFNpZ24wHhcNMTQxMjEwMDAwMDAwWhcNMzQxMjEwMDAwMDAwWjBMMSAwHgYD
VQQLExdHbG9iYWxTaWduIFJvb3QgQ0EgLSBSNjETMBEGA1UEChMKR2xvYmFsU2lnbjETMBEG
A1UEAxMKR2xvYmFsU2lnbjCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAJUH6HPK
ZvnsFMp7PPcNCPG0RQssgrRIxutbPK6DuEGSMxSkb3/pKszGsIhrxbaJ0cay/xTOURQh7Erd
G1rG1ofuTToVBu1kZguSgMpE3nOUTvOniX9PeGMIyBJQbUJmL025eShNUhqKGoC3GYEOfsSK
vGRMIRxDaNc9PIrFsmbVkJq3MQbFvuJtMgamHvm566qjuL++gmNQ0PAYid/kD3n16qIfKtJw
LnvnvJO7bVPiSHyMEAc4/2ayd2F+4OqMPKq0pPbzlUoSB239jLKJz9CgYXfIWHSw1CM69106
yqLbnQneXUQtkPGBzVeS+n68UARjNN9rkxi+azayOeSsJDa38O+2HBNXk7besvjihbdzorg1
qkXy4J02oW9UivFyVm4uiMVRQkQVlO6jxTiWm05OWgtH8wY2SXcwvHE35absIQh1/OZhFj93
1dmRl4QKbNQCTXTAFO39OfuD8l4UoQSwC+n+7o/hbguyCLNhZglqsQY6ZZZZwPA1/cnaKI0a
EYdwgQqomnUdnjqGBQCe24DWJfncBZ4nWUx2OVvq+aWh2IMP0f/fMBH5hc8zSPXKbWQULHpY
T9NLCEnFlWQaYw55PfWzjMpYrZxCRXluDocZXFSxZba/jJvcE+kNb7gu3GduyYsRtYQUigAZ
cIN5kZeR1BonvzceMgfYFGM8KEyvAgMBAAGjYzBhMA4GA1UdDwEB/wQEAwIBBjAPBgNVHRMB
Af8EBTADAQH/MB0GA1UdDgQWBBSubAWjkxPioufi1xzWx/B/yGdToDAfBgNVHSMEGDAWgBSu
bAWjkxPioufi1xzWx/B/yGdToDANBgkqhkiG9w0BAQwFAAOCAgEAgyXt6NH9lVLNnsAEoJFp
5lzQhN7craJP6Ed41mWYqVuoPId8AorRbrcWc+ZfwFSY1XS+wc3iEZGtIxg93eFyRJa0lV7A
e46ZeBZDE1ZXs6KzO7V33EByrKPrmzU+sQghoefEQzd5Mr6155wsTLxDKZmOMNOsIeDjHfrY
BzN2VAAiKrlNIC5waNrlU/yDXNOd8v9EDERm8tLjvUYAGm0CuiVdjaExUd1URhxN25mW7xoc
BFymFe944Hn+Xds+qkxV/ZoVqW/hpvvfcDDpw+5CRu3CkwWJ+n1jez/QcYF8AOiYrg54NMMl
+68KnyBr3TsTjxKM4kEaSHpzoHdpx7Zcf4LIHv5YGygrqGytXm3ABdJ7t+uA/iU3/gKbaKxC
XcPu9czc8FB10jZpnOZ7BN9uBmm23goJSFmH63sUYHpkqmlD75HHTOwY3WzvUy2MmeFe8nI+
z1TIvWfspA9MRf/TuTAjB0yPEL+GltmZWrSZVxykzLsViVO6LAUP5MSeGbEYNNVMnbrt9x+v
JJUEeKgDu+6B5dpffItKoZB0JaezPkvILFa9x8jvOOJckvB595yEunQtYQEgfn7R8k8HWV+L
LUNS60YMlOH1Zkd5d9VUWx+tJDfLRVpOoERIyNiwmcUVhAn21klJwGW45hpxbqCo8YLoRT5s
1gLXCmeDBVrJpBA=
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIICGzCCAaGgAwIBAgIQQdKd0XLq7qeAwSxs6S+HUjAKBggqhkjOPQQDAzBPMQswCQYDVQQG
EwJVUzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNV
BAMTDElTUkcgUm9vdCBYMjAeFw0yMDA5MDQwMDAwMDBaFw00MDA5MTcxNjAwMDBaME8xCzAJ
BgNVBAYTAlVTMSkwJwYDVQQKEyBJbnRlcm5ldCBTZWN1cml0eSBSZXNlYXJjaCBHcm91cDEV
MBMGA1UEAxMMSVNSRyBSb290IFgyMHYwEAYHKoZIzj0CAQYFK4EEACIDYgAEzZvVn4CDCuwJ
SvMWSj5cz3es3mcFDR0HttwW+1qLFNvicWDEukWVEYmO6gbf9yoWHKS5xcUy4APgHoIYOIvX
RdgKam7mAHf7AlF9ItgKbppbd9/w+kHsOdx1ymgHDB/qo0IwQDAOBgNVHQ8BAf8EBAMCAQYw
DwYDVR0TAQH/BAUwAwEB/zAdBgNVHQ4EFgQUfEKWrt5LSDv6kviejM9ti6lyN5UwCgYIKoZI
zj0EAwMDaAAwZQIwe3lORlCEwkSHRhtFcP9Ymd70/aTSVaYgLXTWNLxBo1BfASdWtL4ndQav
Ei51mI38AjEAi/V3bNTIZargCyzuFJ0nN6T5U6VR5CmD1/iQMVtCnwr1/q4AaOeMSQ+2b1tb
FfLn
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIIFVzCCAz+gAwIBAgINAgPlk28xsBNJiGuiFzANBgkqhkiG9w0BAQwFADBHMQswCQYDVQQG
EwJVUzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIGA1UEAxMLR1RT
IFJvb3QgUjEwHhcNMTYwNjIyMDAwMDAwWhcNMzYwNjIyMDAwMDAwWjBHMQswCQYDVQQGEwJV
UzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIGA1UEAxMLR1RTIFJv
b3QgUjEwggIiMA0GCSqGSIb3DQEBAQUAA4ICDwAwggIKAoICAQC2EQKLHuOhd5s73L+UPreV
p0A8of2C+X0yBoJx9vaMf/vo27xqLpeXo4xL+Sv2sfnOhB2x+cWX3u+58qPpvBKJXqeqUqv4
IyfLpLGcY9vXmX7wCl7raKb0xlpHDU0QM+NOsROjyBhsS+z8CZDfnWQpJSMHobTSPS5g4M/S
CYe7zUjwTcLCeoiKu7rPWRnWr4+wB7CeMfGCwcDfLqZtbBkOtdh+JhpFAz2weaSUKK0Pfybl
qAj+lug8aJRT7oM6iCsVlgmy4HqMLnXWnOunVmSPlk9orj2XwoSPwLxAwAtcvfaHszVsrBhQ
f4TgTM2S0yDpM7xSma8ytSmzJSq0SPly4cpk9+aCEI3oncKKiPo4Zor8Y/kB+Xj9e1x3+naH
+uzfsQ55lVe0vSbv1gHR6xYKu44LtcXFilWr06zqkUspzBmkMiVOKvFlRNACzqrOSbTqn3yD
sEB750Orp2yjj32JgfpMpf/VjsPOS+C12LOORc92wO1AK/1TD7Cn1TsNsYqiA94xrcx36m97
PtbfkSIS5r762DL8EGMUUXLeXdYWk70paDPvOmbsB4om3xPXV2V4J95eSRQAogB/mqghtqmx
lbCluQ0WEdrHbEg8QOB+DVrNVjzRlwW5y0vtOUucxD/SVRNuJLDWcfr0wbrM7Rv1/oFB2ACY
PTrIrnqYNxgFlQIDAQABo0IwQDAOBgNVHQ8BAf8EBAMCAYYwDwYDVR0TAQH/BAUwAwEB/zAd
BgNVHQ4EFgQU5K8rJnEaK0gnhS9SZizv8IkTcT4wDQYJKoZIhvcNAQEMBQADggIBAJ+qQibb
C5u+/x6Wki4+omVKapi6Ist9wTrYggoGxval3sBOh2Z5ofmmWJyq+bXmYOfg6LEeQkEzCzc9
zolwFcq1JKjPa7XSQCGYzyI0zzvFIoTgxQ6KfF2I5DUkzps+GlQebtuyh6f88/qBVRRiClmp
IgUxPoLW7ttXNLwzldMXG+gnoot7TiYaelpkttGsN/H9oPM47HLwEXWdyzRSjeZ2axfG34ar
J45JK3VmgRAhpuo+9K4l/3wV3s6MJT/KYnAK9y8JZgfIPxz88NtFMN9iiMG1D53Dn0reWVlH
xYciNuaCp+0KueIHoI17eko8cdLiA6EfMgfdG+RCzgwARWGAtQsgWSl4vflVy2PFPEz0tv/b
al8xa5meLMFrUKTX5hgUvYU/Z6tGn6D/Qqc6f1zLXbBwHSs09dR2CQzreExZBfMzQsNhFRAb
d03OIozUhfJFfbdT6u9AWpQKXCBfTkBdYiJ23//OYb2MI3jSNwLgjt7RETeJ9r/tSQdirpLs
QBqvFAnZ0E6yove+7u7Y/9waLd64NnHi/Hm3lCXRSHNboTXns5lndcEZOitHTtNCjv0xyBZm
2tIMPNuzjsmhDYAPexZ3FL//2wmUspO8IFgV6dtxQ/PeEMMA3KgqlbbC1j+Qa3bbbP6MvPJw
NQzcmRk13NfIRmPVNnGuV/u3gm3c
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIIFVzCCAz+gAwIBAgINAgPlrsWNBCUaqxElqjANBgkqhkiG9w0BAQwFADBHMQswCQYDVQQG
EwJVUzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIGA1UEAxMLR1RT
IFJvb3QgUjIwHhcNMTYwNjIyMDAwMDAwWhcNMzYwNjIyMDAwMDAwWjBHMQswCQYDVQQGEwJV
UzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIGA1UEAxMLR1RTIFJv
b3QgUjIwggIiMA0GCSqGSIb3DQEBAQUAA4ICDwAwggIKAoICAQDO3v2m++zsFDQ8BwZabFn3
GTXd98GdVarTzTukk3LvCvptnfbwhYBboUhSnznFt+4orO/LdmgUud+tAWyZH8QiHZ/+cnfg
LFuv5AS/T3KgGjSY6Dlo7JUle3ah5mm5hRm9iYz+re026nO8/4Piy33B0s5Ks40FnotJk9/B
W9BuXvAuMC6C/Pq8tBcKSOWIm8Wba96wyrQD8Nr0kLhlZPdcTK3ofmZemde4wj7I0BOdre7k
RXuJVfeKH2JShBKzwkCX44ofR5GmdFrS+LFjKBC4swm4VndAoiaYecb+3yXuPuWgf9RhD1FL
PD+M2uFwdNjCaKH5wQzpoeJ/u1U8dgbuak7MkogwTZq9TwtImoS1mKPV+3PBV2HdKFZ1E66H
jucMUQkQdYhMvI35ezzUIkgfKtzra7tEscszcTJGr61K8YzodDqs5xoic4DSMPclQsciOzsS
rZYuxsN2B6ogtzVJV+mSSeh2FnIxZyuWfoqjx5RWIr9qS34BIbIjMt/kmkRtWVtd9QCgHJvG
eJeNkP+byKq0rxFROV7Z+2et1VsRnTKaG73VululycslaVNVJ1zgyjbLiGH7HrfQy+4W+9Om
TN6SpdTi3/UGVN4unUu0kzCqgc7dGtxRcw1PcOnlthYhGXmy5okLdWTK1au8CcEYof/UVKGF
PP0UJAOyh9OktwIDAQABo0IwQDAOBgNVHQ8BAf8EBAMCAYYwDwYDVR0TAQH/BAUwAwEB/zAd
BgNVHQ4EFgQUu//KjiOfT5nK2+JopqUVJxce2Q4wDQYJKoZIhvcNAQEMBQADggIBAB/Kzt3H
vqGf2SdMC9wXmBFqiN495nFWcrKeGk6c1SuYJF2ba3uwM4IJvd8lRuqYnrYb/oM80mJhwQTt
zuDFycgTE1XnqGOtjHsB/ncw4c5omwX4Eu55MaBBRTUoCnGkJE+M3DyCB19m3H0Q/gxhswWV
7uGugQ+o+MePTagjAiZrHYNSVc61LwDKgEDg4XSsYPWHgJ2uNmSRXbBoGOqKYcl3qJfEycel
/FVL8/B/uWU9J2jQzGv6U53hkRrJXRqWbTKH7QMgyALOWr7Z6v2yTcQvG99fevX4i8buMTol
UVVnjWQye+mew4K6Ki3pHrTgSAai/GevHyICc/sgCq+dVEuhzf9gR7A/Xe8bVr2XIZYtCtFe
nTgCR2y59PYjJbigapordwj6xLEokCZYCDzifqrXPW+6MYgKBesntaFJ7qBFVHvmJ2WZICGo
o7z7GJa7Um8M7YNRTOlZ4iBgxcJlkoKM8xAfDoqXvneCbT+PHV28SSe9zE8P4c52hgQjxcCM
Elv924SgJPFI/2R80L5cFtHvma3AH/vLrrw4IgYmZNralw4/KBVEqE8AyvCazM90arQ+POuV
7LXTWtiBmelDGDfrs7vRWGJB82bSj6p4lVQgw1oudCvV0b4YacCs1aTPObpRhANl6WLAYv7Y
TVWW4tAR+kg0Eeye7QUd5MjWHYbL
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIICCTCCAY6gAwIBAgINAgPluILrIPglJ209ZjAKBggqhkjOPQQDAzBHMQswCQYDVQQGEwJV
UzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIGA1UEAxMLR1RTIFJv
b3QgUjMwHhcNMTYwNjIyMDAwMDAwWhcNMzYwNjIyMDAwMDAwWjBHMQswCQYDVQQGEwJVUzEi
MCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIGA1UEAxMLR1RTIFJvb3Qg
UjMwdjAQBgcqhkjOPQIBBgUrgQQAIgNiAAQfTzOHMymKoYTey8chWEGJ6ladK0uFxh1MJ7x/
JlFyb+Kf1qPKzEUURout736GjOyxfi//qXGdGIRFBEFVbivqJn+7kAHjSxm65FSWRQmx1WyR
RK2EE46ajA2ADDL24CejQjBAMA4GA1UdDwEB/wQEAwIBhjAPBgNVHRMBAf8EBTADAQH/MB0G
A1UdDgQWBBTB8Sa6oC2uhYHP0/EqEr24Cmf9vDAKBggqhkjOPQQDAwNpADBmAjEA9uEglRR7
VKOQFhG/hMjqb2sXnh5GmCCbn9MN2azTL818+FsuVbu/3ZL3pAzcMeGiAjEA/JdmZuVDFhOD
3cffL74UOO0BzrEXGhF16b0DjyZ+hOXJYKaV11RZt+cRLInUue4X
-----END CERTIFICATE-----
-----BEGIN CERTIFICATE-----
MIICCTCCAY6gAwIBAgINAgPlwGjvYxqccpBQUjAKBggqhkjOPQQDAzBHMQswCQYDVQQGEwJV
UzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIGA1UEAxMLR1RTIFJv
b3QgUjQwHhcNMTYwNjIyMDAwMDAwWhcNMzYwNjIyMDAwMDAwWjBHMQswCQYDVQQGEwJVUzEi
MCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIGA1UEAxMLR1RTIFJvb3Qg
UjQwdjAQBgcqhkjOPQIBBgUrgQQAIgNiAATzdHOnaItgrkO4NcWBMHtLSZ37wWHO5t5GvWvV
YRg1rkDdc/eJkTBa6zzuhXyiQHY7qca4R9gq55KRanPpsXI5nymfopjTX15YhmUPoYRlBtHc
i8nHc8iMai/lxKvRHYqjQjBAMA4GA1UdDwEB/wQEAwIBhjAPBgNVHRMBAf8EBTADAQH/MB0G
A1UdDgQWBBSATNbrdP9JNqPV2Py1PsVq8JQdjDAKBggqhkjOPQQDAwNpADBmAjEA6ED/g94D
9J+uHXqnLrmvT/aDHQ4thQEd0dlq7A/Cr8deVl5c1RxYIigL9zC2L7F8AjEA8GE8p/SgguMh
1YQdc4acLa/KNJvxn7kjNuK8YAOdgLOaVsjh4rsUecrNIdSUtUlD
-----END CERTIFICATE-----
)PEM";
constexpr time_t RELAY_CERT_TIME = 1795441970;
char telemetryPayload[3650];
char pairingLine[72] = {};
size_t pairingLength = 0;
bool pairingOverflow = false;
String relayAuthorization;
QueueHandle_t telemetryFrames;
uint32_t publishAt = 0;

void sendFrames(void *) {
  WiFi.mode(WIFI_STA);
  WiFi.begin("Wokwi-GUEST", "", 6);
  timeval initial = { RELAY_CERT_TIME, 0 };
  if (time(nullptr) < RELAY_CERT_TIME) settimeofday(&initial, nullptr);
  WiFiClientSecure transport;
  transport.setInsecure();  // demo: serveo 证书不在内置根证书里
  transport.setHandshakeTimeout(8);
  HTTPClient client;
  client.setReuse(true);
  client.setConnectTimeout(5000);
  client.setTimeout(5000);
  char frame[sizeof(telemetryPayload)];
  bool announced = false;
  while (true) {
    if (WiFi.status() != WL_CONNECTED) {
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (xQueueReceive(telemetryFrames, frame, pdMS_TO_TICKS(1000)) != pdTRUE) continue;
    if (!client.begin(transport, ACTIVE_RELAY)) continue;
    client.addHeader("Content-Type", "application/json");
    client.addHeader("Authorization", relayAuthorization);
    const int code = client.POST(frame);
    client.end();
    if (code == 204 && !announced) {
      Serial.println("LIVE: first snapshot sent to the phone dashboard");
      announced = true;
    } else if (code != 204 && code != 429) {
      Serial.printf("LIVE: upload pending (%d)\n", code);
      vTaskDelay(pdMS_TO_TICKS(2500));
    }
  }
}

void readPairing() {
  while (Serial.available()) {
    const char value = (char)Serial.read();
    if (value != '\n' && value != '\r') {
      if (pairingLength + 1 < sizeof(pairingLine)) pairingLine[pairingLength++] = value;
      else pairingOverflow = true;
      continue;
    }
    pairingLine[pairingLength] = '\0';
    const char *code = pairingLine + 5;
    if (!pairingOverflow && strncmp(pairingLine, "LINK ", 5) == 0 &&
        strlen(code) == 48 && strspn(code, "0123456789abcdef") == 48) {
      if (!telemetryFrames) {
        relayAuthorization = String("Bearer ") + code;
        telemetryFrames = xQueueCreate(1, sizeof(telemetryPayload));
        if (telemetryFrames) {
          Serial.println("LIVE: paired with private dashboard relay");
          xTaskCreate(sendFrames, "telemetry", 20000, nullptr, 1, nullptr);
        }
      }
    }
    memset(pairingLine, 0, sizeof(pairingLine));
    pairingLength = 0;
    pairingOverflow = false;
  }
}

void publishTelemetry() {
  const Route &route = mode == Recording ? pendingRoute : savedRoute;
  const bool replayActive = mode == Playing || mode == Stopped;
  const int progress = replayActive ? segmentIndex : (mode == Done || mode == Recording ? route.count : 0);
  const float fraction = replayActive && pulseCount ? (float)stepIndex / pulseCount : 0.0f;
  int offset = snprintf(telemetryPayload, sizeof(telemetryPayload),
      "{\"v\":1,\"ms\":%lu,\"w\":%d,\"t\":%d,\"h\":%d,\"m\":\"%s\",\"x\":%.5f,\"y\":%.5f,\"a\":%.5f,\"p\":%d,\"f\":%.4f,\"r\":[",
      (unsigned long)millis(), water, target, heating, modeName(), x, y, heading, progress, fraction);
  if (offset < 0 || (size_t)offset >= sizeof(telemetryPayload)) return;
  for (int index = 0; index < route.count; ++index) {
    const Segment &segment = route.segments[index];
    const size_t remaining = sizeof(telemetryPayload) - offset;
    const int written = snprintf(telemetryPayload + offset, remaining, "%s[%d,%d]", index ? "," : "", segment.left, segment.right);
    if (written < 0 || (size_t)written >= remaining) return;
    offset += written;
  }
  if ((size_t)offset + 3 > sizeof(telemetryPayload)) return;
  telemetryPayload[offset++] = ']';
  telemetryPayload[offset++] = '}';  telemetryPayload[offset] = '\0';
  Serial.println(String("TLM ") + telemetryPayload);
  telemetryPayload[offset] = '\0';
  xQueueOverwrite(telemetryFrames, telemetryPayload);
}

void serviceTelemetry(uint32_t now) {
  readPairing();
  if (!telemetryFrames || (int32_t)(now - publishAt) < 0) return;
  publishAt = now + TELEMETRY_INTERVAL_MS;
  publishTelemetry();
}

void setup() {
  pinMode(HEATER, OUTPUT);
  digitalWrite(HEATER, LOW);
  pinMode(MOTOR_EN, INPUT_PULLUP);
  digitalWrite(MOTOR_EN, HIGH);
  pinMode(MOTOR_EN, OUTPUT);
  for (const uint8_t pin : {STEP_L, DIR_L, STEP_R, DIR_R}) pinMode(pin, OUTPUT);
  for (const uint8_t pin : {ENCODER_L_A, ENCODER_L_B, ENCODER_R_A, ENCODER_R_B}) pinMode(pin, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(ENCODER_L_A), leftEncoder, FALLING);
  attachInterrupt(digitalPinToInterrupt(ENCODER_R_A), rightEncoder, FALLING);
  recordButton.begin(recordPressed);
  playButton.begin(playPressed);
  minusButton.begin(minusPressed);
  plusButton.begin(plusPressed);
  Serial.begin(115200);
  Wire.begin(21, 22, 100000);
  lcdBegin();
  loadRoute();
  Serial.println("LIVE: waiting for relay pairing in Serial Monitor");
  // 演示：不直接联网（云端模拟器访问不到本机），把遥测打到串口，
  // 由电脑侧的桥接脚本转发给手机看板。
  telemetryFrames = xQueueCreate(1, sizeof(telemetryPayload));
}

void loop() {
  const uint32_t now = millis();
  if (recordButton.pressed(now)) toggleRecording(now);
  if (playButton.pressed(now)) togglePlayback();
  const bool lower = minusButton.pressed(now), raise = plusButton.pressed(now);
  if (lower != raise) {
    target = constrain(target + (raise ? 1 : -1), 35, 43);
    nextTemperature = now;
  }
  if (mode == Recording && (int32_t)(now - nextSample) >= 0) {
    nextSample = now + SAMPLE_MS;
    captureSample();
  }
  if (mode == Playing) playbackStep();
  if ((int32_t)(now - nextTemperature) >= 0) {
    nextTemperature = now + 100;
    temperatureControl();
  }
  if ((int32_t)(now - nextDisplay) >= 0) {
    nextDisplay = now + 160;
    refreshDisplay();
  }
  serviceTelemetry(now);
  delay(1);
}
