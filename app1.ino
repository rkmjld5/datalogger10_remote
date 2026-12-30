
/*
  ============================================================
  PROJECT: DATALOGGER9_REMOTE
  BOARD: ESP8266 NodeMCU
  THREE CONTROLLERS: ESP0001, ESP0002, ESP0003

  MASTER:
    ESP0001

  SLAVES:
    ESP0002
    ESP0003

  OPERATION:
    1. ESP0001 starts a new server cycle.
    2. All three controllers read their potentiometers.
    3. All three submit their readings to Render.
    4. Render combines the three readings into ONE logs row.
    5. ESP0001 retrieves the completed combined result.
    6. ESP0001 saves it to BOTH SD and LittleFS.
    7. ESP0002 and ESP0003 never save combined CSV records.

  IMPORTANT:
    Change only DEVICE_ID for each ESP8266.

  SD WIRING:
    CS   = D0
    SCK  = D5
    MISO = D6
    MOSI = D7

  LITTLEFS:
    /networks.txt
    /sensor_data.csv

  SD:
    /sensor_data.csv

  TIME:
    NTP UTC + automatically detected IANA timezone.
  ============================================================
*/

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <LittleFS.h>
#include <FS.h>
#include <SPI.h>
#include <SD.h>
#include <time.h>
#include <ArduinoJson.h>

// ============================================================
// 1. DEVICE CONFIGURATION
// ============================================================

// Change this for each controller.
const char* DEVICE_ID = "ESP0001";

// ESP0002 board: "ESP0002"
// ESP0003 board: "ESP0003"

const char* START_CYCLE_URL =
  "https://datalogger9-remote.onrender.com/start_cycle.php";

const char* GET_CYCLE_URL =
  "https://datalogger9-remote.onrender.com/get_cycle.php";

const char* RECEIVE_SENSOR_URL =
  "https://datalogger9-remote.onrender.com/receive_sensor.php";

const char* SYNC_SD_URL =
  "https://datalogger9-remote.onrender.com/sync_sdcard.php";

const char* SYNC_LITTLEFS_URL =
  "https://datalogger9-remote.onrender.com/sync_littlefs.php";

// Enter the same token as Render .env ESP_API_TOKEN.
const char* ESP_API_TOKEN = "EspSwitch52026";

const uint8_t SD_CS_PIN = D0;

// ============================================================
// 2. INTERVALS
// ============================================================

const unsigned long MASTER_INTERVAL = 15000;
const unsigned long SLAVE_POLL_INTERVAL = 3000;

const unsigned long WIFI_RETRY_INTERVAL = 10000;
const unsigned long SENSOR_RETRY_INTERVAL = 5000;

const unsigned long TIMEZONE_RETRY_INTERVAL = 300000;
const unsigned long TIMEZONE_REFRESH_INTERVAL = 21600000;

// ============================================================
// 3. CSV HEADER
// ============================================================

const char* CSV_HEADER =
  "id,value1,value2,value3,Date,Time,TimeStamp,timezone,device_id";

// ============================================================
// 4. GLOBAL VARIABLES
// ============================================================

String timezoneName = "UTC";

long timezoneOffsetSeconds = 0;

bool timezoneDetected = false;
bool timeReady = false;

bool littleFsReady = false;
bool sdReady = false;

bool pendingReading = false;

bool uploadRunning = false;
bool stopUploadRequested = false;

unsigned long lastRemoteCommandPoll = 0;
unsigned long lastUploadSuccessful = 0;
unsigned long lastUploadFailed = 0;
const unsigned long REMOTE_COMMAND_POLL_INTERVAL = 10000;

const char* REMOTE_CONTROL_URL =
  "https://datalogger9-remote.onrender.com/remote_control.php";

String activeCycleId = "";

String pendingCycleId = "";
String pendingValue = "";

long pendingEpoch = 0;

unsigned long lastWifiAttempt = 0;
unsigned long lastMasterCycle = 0;
unsigned long lastSlavePoll = 0;
unsigned long lastSensorSend = 0;
unsigned long lastTimezoneAttempt = 0;

// ============================================================
// 5. MASTER / SLAVE
// ============================================================

bool isMaster() {
  return strcmp(DEVICE_ID, "ESP0001") == 0;
}

void say(const String &s) {
  Serial.println(s);
}

// ============================================================
// 6. LITTLEFS WIFI CREDENTIALS
// ============================================================

bool saveNetworks(
  const String &ssid,
  const String &password
) {
  File f = LittleFS.open("/networks.txt", "w");

  if (!f) return false;

  f.println(ssid);
  f.println(password);
  f.println("");

  f.close();

  return true;
}

bool readNetworks(
  String &ssid,
  String &password
) {
  if (!littleFsReady) return false;

  if (!LittleFS.exists("/networks.txt")) return false;

  File f = LittleFS.open("/networks.txt", "r");

  if (!f) return false;

  ssid = f.readStringUntil('\n');
  password = f.readStringUntil('\n');

  ssid.trim();
  password.trim();

  f.close();

  return ssid.length() > 0;
}

// ============================================================
// 7. WIFI CONNECTION
// ============================================================

bool connectWiFi() {

  String ssid;
  String password;

  if (!readNetworks(ssid, password)) {
    say("No WiFi credentials. Use SET WIFI.");
    return false;
  }

  WiFi.mode(WIFI_STA);

  WiFi.begin(
    ssid.c_str(),
    password.c_str()
  );

  say("Connecting to WiFi: " + ssid);

  unsigned long started = millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - started < 20000
  ) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {

    say("WiFi connected.");
    say("IP: " + WiFi.localIP().toString());

    return true;
  }

  say("WiFi connection failed.");

  return false;
}

// ============================================================
// 8. NTP UTC TIME
// ============================================================

void setupNTP() {

  configTime(
    0,
    0,
    "pool.ntp.org",
    "time.google.com",
    "time.nist.gov"
  );

  say("Synchronizing UTC time...");

  time_t now = time(nullptr);

  unsigned long started = millis();

  while (
    now < 1700000000 &&
    millis() - started < 20000
  ) {
    delay(500);
    now = time(nullptr);
  }

  timeReady = (now >= 1700000000);

  say(
    timeReady
      ? "NTP time synchronized."
      : "NTP synchronization failed."
  );
}

// ============================================================
// 9. AUTOMATIC TIMEZONE DETECTION
// ============================================================

void detectTimezone() {

  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClient client;
  HTTPClient http;

  const char* geoUrl =
    "http://ip-api.com/json/?fields=status,timezone,offset";

  if (!http.begin(client, geoUrl)) {

    say("Timezone lookup could not start.");

    return;
  }

  http.setTimeout(10000);

  int code = http.GET();

  if (code != HTTP_CODE_OK) {

    say("Timezone HTTP error: " + String(code));

    http.end();

    return;
  }

  String body = http.getString();

  http.end();

  DynamicJsonDocument doc(512);

  if (
    deserializeJson(doc, body) !=
    DeserializationError::Ok
  ) {
    say("Invalid timezone response.");
    return;
  }

  String status = doc["status"] | "";
  String detected = doc["timezone"] | "";

  if (
    status != "success" ||
    detected.length() == 0 ||
    !doc.containsKey("offset")
  ) {
    say("Timezone detection unsuccessful.");
    return;
  }

  timezoneName = detected;

  timezoneOffsetSeconds =
    doc["offset"].as<long>();

  timezoneDetected = true;

  say("Detected timezone: " + timezoneName);

  say(
    "UTC offset seconds: " +
    String(timezoneOffsetSeconds)
  );
}

// ============================================================
// 10. EPOCH FUNCTIONS
// ============================================================

long getCurrentEpoch() {

  time_t now = time(nullptr);

  if (now < 1700000000) return 0;

  return (long)now;
}

String formatEpoch(long epoch, bool utc) {

  time_t t = (time_t)epoch;

  if (!utc) {
    t += (time_t)timezoneOffsetSeconds;
  }

  struct tm tmv;

  gmtime_r(&t, &tmv);

  char buf[24];

  strftime(
    buf,
    sizeof(buf),
    "%Y-%m-%d %H:%M:%S",
    &tmv
  );

  return String(buf);
}

// ============================================================
// 11. CSV INITIALIZATION
// ============================================================

template <typename T>
bool ensureCsv(
  T &filesystem,
  const char* path
) {

  if (filesystem.exists(path)) return true;

  File f = filesystem.open(path, "w");

  if (!f) return false;

  f.println(CSV_HEADER);

  f.close();

  return true;
}

// ============================================================
// 12. CHECK DUPLICATE CYCLE ID
// ============================================================

template <typename T>
bool fileHasCycleId(
  T &filesystem,
  const char* path,
  const String &cycleId
) {

  if (!filesystem.exists(path)) return false;

  File f = filesystem.open(path, "r");

  if (!f) return false;

  bool found = false;

  f.readStringUntil('\n');

  while (f.available()) {

    String line = f.readStringUntil('\n');

    line.trim();

    int comma = line.indexOf(',');

    if (comma < 0) continue;

    String storedId =
      line.substring(0, comma);

    if (storedId == cycleId) {

      found = true;

      break;
    }
  }

  f.close();

  return found;
}

// ============================================================
// 13. APPEND CSV WITHOUT DUPLICATES
// ============================================================

template <typename T>
bool appendCsvIfMissing(
  T &filesystem,
  const char* path,
  const String &cycleId,
  const String &row
) {

  if (!ensureCsv(filesystem, path)) {
    return false;
  }

  if (
    fileHasCycleId(
      filesystem,
      path,
      cycleId
    )
  ) {
    return true;
  }

  File f = filesystem.open(path, "a");

  if (!f) return false;

  size_t written = f.println(row);

  f.flush();

  f.close();

  return written > 0;
}

// ============================================================
// 14. SAVE COMBINED RECORD
// ONLY ESP0001 IS ALLOWED
// ============================================================

bool saveCombinedRecord(
  const String &cycleId,
  const String &value1,
  const String &value2,
  const String &value3,
  long sampleEpoch,
  const String &recordTimezone
) {

  if (!isMaster()) {

    say("ERROR: Only ESP0001 can save combined records.");

    return false;
  }

  if (
    cycleId.length() == 0 ||
    sampleEpoch <= 0
  ) {
    say("Invalid combined record.");

    return false;
  }

  String dateTime =
    formatEpoch(sampleEpoch, false);

  String utcTime =
    formatEpoch(sampleEpoch, true);

  String date =
    dateTime.substring(0, 10);

  String clock =
    dateTime.substring(11, 19);

  String deviceSet =
    "ESP0001,ESP0002,ESP0003";

  String row =
    cycleId + "," +
    value1 + "," +
    value2 + "," +
    value3 + "," +
    date + "," +
    clock + "," +
    utcTime + "," +
    recordTimezone + "," +
    deviceSet;

  // Retry SD initialization if necessary.

  if (!sdReady) {
    sdReady = SD.begin(SD_CS_PIN);
  }

  // Save independently to both filesystems.

  bool fsSaved = false;
  bool sdSaved = false;

  if (littleFsReady) {

    fsSaved = appendCsvIfMissing(
      LittleFS,
      "/sensor_data.csv",
      cycleId,
      row
    );
  }

  if (sdReady) {

    sdSaved = appendCsvIfMissing(
      SD,
      "/sensor_data.csv",
      cycleId,
      row
    );
  }

  say("");
  say("COMBINED RECORD STORAGE");
  say("Cycle ID: " + cycleId);

  say(
    String("LittleFS: ") +
    (fsSaved ? "SAVED/EXISTS" : "FAILED")
  );

  say(
    String("SD card: ") +
    (sdSaved ? "SAVED/EXISTS" : "FAILED")
  );

  return fsSaved && sdSaved;
}

// ============================================================
// 15. URL ENCODING
// ============================================================

String urlEncode(const String &value) {

  const char *hex =
    "0123456789ABCDEF";

  String out;

  for (size_t i = 0; i < value.length(); i++) {

    uint8_t c = (uint8_t)value[i];

    if (
      (c >= 'a' && c <= 'z') ||
      (c >= 'A' && c <= 'Z') ||
      (c >= '0' && c <= '9') ||
      c == '-' || c == '_' ||
      c == '.' || c == '~'
    ) {

      out += (char)c;

    } else if (c == ' ') {

      out += '+';

    } else {

      out += '%';

      out += hex[(c >> 4) & 0x0F];

      out += hex[c & 0x0F];
    }
  }

  return out;
}

// ============================================================
// 16. CSV PARSER
// ============================================================

bool parseCsvLine(
  String line,
  String fields[9]
) {

  line.trim();

  int start = 0;

  for (int i = 0; i < 8; i++) {

    int comma =
      line.indexOf(',', start);

    if (comma < 0) return false;

    fields[i] =
      line.substring(start, comma);

    start = comma + 1;
  }

  fields[8] =
    line.substring(start);

  fields[8].trim();

  return fields[0].length() > 0;
}

// ============================================================
// 17. HISTORICAL CSV UPLOAD
// ============================================================

bool postHistoricalRow(
  const String &url,
  String fields[9],
  String &response
) {

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  String body =
    "csv_id=" + urlEncode(fields[0]) +
    "&value1=" + urlEncode(fields[1]) +
    "&value2=" + urlEncode(fields[2]) +
    "&value3=" + urlEncode(fields[3]) +
    "&Date=" + urlEncode(fields[4]) +
    "&Time=" + urlEncode(fields[5]) +
    "&TimeStamp=" + urlEncode(fields[6]) +
    "&timezone=" + urlEncode(fields[7]) +
    "&device_id=" + urlEncode(fields[8]);

  BearSSL::WiFiClientSecure client;

  client.setInsecure();

  HTTPClient https;

  if (!https.begin(client, url)) {
    return false;
  }

  https.setTimeout(30000);

  https.addHeader(
    "Content-Type",
    "application/x-www-form-urlencoded"
  );

  https.addHeader(
    "X-API-Token",
    ESP_API_TOKEN
  );

  int code = https.POST(body);

  response = https.getString();

  https.end();

  say("Historical upload HTTP: " + String(code));

  say("Server response: " + response);

  return code >= 200 && code < 300;
}

// ============================================================
// 18. STOP UPLOAD SUPPORT
// ============================================================

bool readStopUploadCommand() {

  if (!Serial.available()) return false;

  String command =
    Serial.readStringUntil('\n');

  command.trim();

  command.toUpperCase();

  if (command == "STOP UPLOAD") {

    stopUploadRequested = true;

    say("Upload stop requested.");

    return true;
  }

  return false;
}

// ============================================================
// 19. UPLOAD CSV FILE
// ============================================================

template <typename T>
void uploadCsvFromFilesystem(
  T &filesystem,
  bool fromSD,
  const char* endpoint
) {

  const char* path =
    "/sensor_data.csv";

  if (!ensureCsv(filesystem, path)) {

    say("Cannot initialize CSV.");

    return;
  }

  File f = filesystem.open(path, "r");

  if (!f) {

    say("Cannot read CSV file.");

    return;
  }

  uploadRunning = true;

  stopUploadRequested = false;

  unsigned long uploaded = 0;
  unsigned long failed = 0;
  lastUploadSuccessful = 0;
  lastUploadFailed = 0;

  f.readStringUntil('\n');

  say(
    fromSD
      ? "Starting SD-card historical upload..."
      : "Starting LittleFS historical upload..."
  );

  say("Send STOP UPLOAD to interrupt.");

  while (f.available()) {

    if (
      readStopUploadCommand() ||
      stopUploadRequested
    ) {
      break;
    }

    String line =
      f.readStringUntil('\n');

    line.trim();

    if (line.length() == 0) continue;

    String fields[9];

    if (!parseCsvLine(line, fields)) {

      failed++;

      say("Skipping malformed CSV row.");

      continue;
    }

    String response;

    bool ok = postHistoricalRow(
      String(endpoint),
      fields,
      response
    );

    if (ok) {

      DynamicJsonDocument doc(768);

      if (
        deserializeJson(doc, response) ==
          DeserializationError::Ok &&
        (doc["ok"] | false)
      ) {

        uploaded++;

      } else {

        failed++;
      }

    } else {

      failed++;

      say("Historical upload failed.");
    }

    delay(150);

    yield();
  }

  f.close();

  lastUploadSuccessful = uploaded;
  lastUploadFailed = failed;

  uploadRunning = false;

  say("");
  say("HISTORICAL UPLOAD FINISHED");

  say("Successful: " + String(uploaded));

  say("Failed: " + String(failed));

  if (stopUploadRequested) {
    say("Upload stopped by user.");
  }
}

// ============================================================
// 20. UPLOAD COMMAND HANDLER
// ============================================================

void uploadCsvFile(bool fromSD) {

  if (!isMaster()) {

    say("Only ESP0001 can upload historical records.");

    return;
  }

  if (uploadRunning) {

    say("Upload already running.");

    return;
  }

  if (WiFi.status() != WL_CONNECTED) {

    say("Connect WiFi before uploading.");

    return;
  }

  if (fromSD) {

    if (!sdReady) {
      sdReady = SD.begin(SD_CS_PIN);
    }

    if (!sdReady) {

      say("SD card unavailable.");

      return;
    }

    uploadCsvFromFilesystem(
      SD,
      true,
      SYNC_SD_URL
    );

  } else {

    if (!littleFsReady) {

      say("LittleFS unavailable.");

      return;
    }

    uploadCsvFromFilesystem(
      LittleFS,
      false,
      SYNC_LITTLEFS_URL
    );
  }
}

// ============================================================
// 21. COUNT CSV RECORDS
// ============================================================

template <typename T>
void countCsv(
  T &filesystem,
  const char* path,
  const String &label
) {

  if (!filesystem.exists(path)) {

    say(label + ": CSV not found.");

    return;
  }

  File f = filesystem.open(path, "r");

  if (!f) {

    say(label + ": cannot read CSV.");

    return;
  }

  unsigned long rows = 0;

  if (f.available()) {
    f.readStringUntil('\n');
  }

  while (f.available()) {

    String line =
      f.readStringUntil('\n');

    line.trim();

    if (line.length()) rows++;
  }

  f.close();

  say(
    label + ": " +
    String(rows) +
    " records"
  );
}

// ============================================================
// 22. HTTPS JSON POST
// ============================================================

bool postJSON(
  const String &url,
  const String &payload,
  String &response
) {

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  BearSSL::WiFiClientSecure client;

  client.setInsecure();

  HTTPClient https;

  if (!https.begin(client, url)) {
    return false;
  }

  https.setTimeout(30000);

  say("POST endpoint: " + url);

  https.addHeader(
    "Content-Type",
    "application/json"
  );

  https.addHeader(
    "X-API-Token",
    ESP_API_TOKEN
  );

  int code = https.POST(payload);

  response = https.getString();

  https.end();

  say("HTTP response: " + String(code));

  say("Server response: " + response);

  return code >= 200 && code < 300;
}

// ============================================================
// 23. MASTER STARTS NEW CYCLE
// ============================================================

bool startNewCycle() {

  if (!isMaster() || !timeReady) {
    return false;
  }

  String payload =
    "{\"device_id\":\"" +
    String(DEVICE_ID) +
    "\"}";

  String response;

  if (!postJSON(
        START_CYCLE_URL,
        payload,
        response
      )) {
    return false;
  }

  DynamicJsonDocument doc(512);

  if (
    deserializeJson(doc, response) !=
      DeserializationError::Ok ||
    !(doc["ok"] | false)
  ) {
    say("Could not start new cycle.");

    return false;
  }

  activeCycleId =
    String((const char*)doc["cycle_id"]);

  say("New master cycle: " + activeCycleId);

  return activeCycleId.length() > 0;
}

// ============================================================
// 24. SLAVES GET MASTER CYCLE
// ============================================================

bool getMasterCycle() {

  if (
    isMaster() ||
    WiFi.status() != WL_CONNECTED
  ) {
    return false;
  }

  BearSSL::WiFiClientSecure client;

  client.setInsecure();

  HTTPClient https;

  if (!https.begin(client, GET_CYCLE_URL)) {
    return false;
  }

  https.addHeader(
    "X-API-Token",
    ESP_API_TOKEN
  );

  int code = https.GET();

  String response = https.getString();

  https.end();

  if (code != HTTP_CODE_OK) {

    say(
      "Cycle query HTTP error: " +
      String(code)
    );

    return false;
  }

  DynamicJsonDocument doc(512);

  if (
    deserializeJson(doc, response) !=
    DeserializationError::Ok
  ) {
    return false;
  }

  if (!(doc["available"] | false)) {
    return false;
  }

  activeCycleId =
    String((const char*)doc["cycle_id"]);

  say("Master cycle received: " + activeCycleId);

  return activeCycleId.length() > 0;
}

// ============================================================
// 25. READ POTENTIOMETER
// ============================================================

String readPotentiometer() {

  return String(analogRead(A0));
}

// ============================================================
// 26. PREPARE SENSOR READING
// ============================================================

void prepareReading() {

  if (!activeCycleId.length()) return;

  long epoch = getCurrentEpoch();

  if (epoch <= 0) {

    say("Time not ready. Reading postponed.");

    return;
  }

  pendingCycleId = activeCycleId;

  pendingValue = readPotentiometer();

  pendingEpoch = epoch;

  pendingReading = true;

  say("Prepared sensor reading.");

  say("Device: " + String(DEVICE_ID));

  say("Cycle: " + pendingCycleId);

  say("Value: " + pendingValue);

  say("Epoch: " + String(pendingEpoch));
}

// ============================================================
// 27. SEND SENSOR READING
//
// IMPORTANT:
// ESP0001 retries until completed.
// Slaves submit their readings normally.
// ONLY ESP0001 checks save_local and stores records.
// ============================================================

void sendSensorReading() {

  if (
    !pendingReading ||
    WiFi.status() != WL_CONNECTED
  ) {
    return;
  }

  if (
    lastSensorSend != 0 &&
    millis() - lastSensorSend <
      SENSOR_RETRY_INTERVAL
  ) {
    return;
  }

  lastSensorSend = millis();

  String payload =
    "{\"device_id\":\"" +
    String(DEVICE_ID) +
    "\",\"value\":\"" +
    pendingValue +
    "\",\"cycle_id\":\"" +
    pendingCycleId +
    "\",\"sample_epoch\":" +
    String(pendingEpoch) +
    ",\"timezone\":\"" +
    timezoneName +
    "\"}";

  String response;

  if (!postJSON(
        RECEIVE_SENSOR_URL,
        payload,
        response
      )) {

    say("Sensor upload failed. Will retry.");

    return;
  }

  DynamicJsonDocument doc(1024);

  if (
    deserializeJson(doc, response) !=
      DeserializationError::Ok ||
    !(doc["ok"] | false)
  ) {

    say("Invalid/rejected sensor response.");

    say("Will retry.");

    return;
  }

  bool completed =
    doc["completed"] | false;

  bool saveLocal =
    doc["save_local"] | false;

  String responseCycle =
    doc["cycle_id"] | "";

  if (responseCycle != pendingCycleId) {

    say("Cycle ID mismatch.");

    say("Keeping pending reading.");

    return;
  }

  // ----------------------------------------------------------
  // CYCLE NOT COMPLETED
  // ----------------------------------------------------------

  if (!completed) {

    if (isMaster()) {

      say(
        "Master reading accepted. " 
        "Waiting for both slaves."
      );

      say("Master will retry this cycle.");

    } else {

      say("Slave reading accepted.");

    }

    // IMPORTANT:
    // Master keeps its pending reading.
    // Slaves can clear theirs and wait for the next poll.

    if (!isMaster()) {

      pendingReading = false;

      pendingCycleId = "";

      pendingValue = "";

      pendingEpoch = 0;

      activeCycleId = "";
    }

    return;
  }

  // ----------------------------------------------------------
  // CYCLE COMPLETED
  // ----------------------------------------------------------

  say("");

  say("SERVER REPORTS CYCLE COMPLETED.");

  say(
    "Completed by: " +
    String(doc["completed_by"] | "UNKNOWN")
  );

  // ----------------------------------------------------------
  // MASTER STORAGE
  // ----------------------------------------------------------

  if (isMaster()) {

    if (!saveLocal) {

      say("ERROR: Server has not authorized local storage.");

      say("ESP0001 will retry.");

      return;
    }

    String v1 = doc["value1"] | "";

    String v2 = doc["value2"] | "";

    String v3 = doc["value3"] | "";

    long epoch = doc["sample_epoch"] | 0;

    String recordTz =
      doc["timezone"] | "UTC";

    if (!saveCombinedRecord(
          pendingCycleId,
          v1,
          v2,
          v3,
          epoch,
          recordTz
        )) {

      say("Local save incomplete.");

      say("ESP0001 will retry completed response.");

      return;
    }

    say("");
    say("====================================");
    say("CYCLE COMPLETED SUCCESSFULLY");
    say("ESP0001 MASTER STORAGE CONFIRMED");
    say("LittleFS: SAVED");
    say("SD CARD: SAVED");
    say("====================================");

  } else {

    // --------------------------------------------------------
    // SLAVE: NEVER STORE COMBINED RECORD
    // --------------------------------------------------------

    say("Cycle completed.");

    say("Slave does not store combined records.");

    if (saveLocal) {

      say("WARNING: Unexpected storage authorization.");

      say("Slave storage remains disabled.");
    }
  }

  // ----------------------------------------------------------
  // CLEAR PENDING STATE
  // ----------------------------------------------------------

  pendingReading = false;

  pendingCycleId = "";

  pendingValue = "";

  pendingEpoch = 0;

  activeCycleId = "";

}

// ============================================================
// 28. SHOW TIME
// ============================================================

void showTime() {

  long epoch = getCurrentEpoch();

  say("UTC epoch: " + String(epoch));

  if (epoch > 0) {

    say(
      "UTC time: " +
      formatEpoch(epoch, true)
    );

    say(
      "Local time: " +
      formatEpoch(epoch, false)
    );
  }
}

// ============================================================
// 29. STATUS
// ============================================================

void showStatus() {

  say("");

  say("PROJECT: datalogger9_remote");

  say("Device ID: " + String(DEVICE_ID));

  say(
    isMaster()
      ? "Role: MASTER"
      : "Role: SLAVE"
  );

  say(
    String("WiFi: ") +
    (WiFi.status() == WL_CONNECTED
      ? "CONNECTED"
      : "DISCONNECTED")
  );

  say("IP: " + WiFi.localIP().toString());

  say("Timezone: " + timezoneName);

  say(
    "UTC offset seconds: " +
    String(timezoneOffsetSeconds)
  );

  say(
    String("Timezone detected: ") +
    (timezoneDetected ? "YES" : "NO")
  );

  say("Active cycle: " + activeCycleId);

  say(
    String("Pending sensor reading: ") +
    (pendingReading ? "YES" : "NO")
  );

  say(
    String("LittleFS: ") +
    (littleFsReady ? "READY" : "NOT READY")
  );

  say(
    String("SD card: ") +
    (sdReady ? "READY" : "NOT READY")
  );

  say("");
}

// ============================================================
// 30. HELP
// ============================================================

void showHelp() {

  say("");

  say("COMMANDS");

  say("HELP");

  say("STATUS");

  say("SHOW WIFI");

  say("SHOW TIME");

  say("CHECK TIMEZONE");

  say("SET WIFI");

  say("CLEAR WIFI");

  say("READ SENSOR");

  say("SHOW CSV");

  say("UPLOAD SD CARD");

  say("UPLOAD LITTLEFS");

  say("STOP UPLOAD");

  say("RESTART");

  say("");
}

// ============================================================
// 31. SERIAL COMMAND HANDLER
// ============================================================

void handleSerial() {

  if (!Serial.available()) return;

  String command =
    Serial.readStringUntil('\n');

  command.trim();

  command.toUpperCase();

  if (command == "HELP") {

    showHelp();
  }

  else if (command == "STATUS") {

    showStatus();
  }

  else if (command == "SHOW TIME") {

    showTime();
  }

  else if (command == "CHECK TIMEZONE") {

    detectTimezone();
  }

  else if (command == "READ SENSOR") {

    say(
      "A0 value: " +
      readPotentiometer()
    );
  }

  else if (command == "SHOW CSV") {

    if (!isMaster()) {

      say("Only ESP0001 stores combined CSV records.");

    } else {

      if (littleFsReady) {

        countCsv(
          LittleFS,
          "/sensor_data.csv",
          "LittleFS"
        );
      }

      if (sdReady) {

        countCsv(
          SD,
          "/sensor_data.csv",
          "SD card"
        );
      }
    }
  }

  else if (command == "UPLOAD SD CARD") {

    uploadCsvFile(true);
  }

  else if (command == "UPLOAD LITTLEFS") {

    uploadCsvFile(false);
  }

  else if (command == "STOP UPLOAD") {

    if (uploadRunning) {

      stopUploadRequested = true;

      say("Upload stop requested.");

    } else {

      say("No upload is running.");
    }
  }

  else if (command == "SHOW WIFI") {

    String ssid;
    String password;

    if (readNetworks(ssid, password)) {

      say("SSID: " + ssid);

      say("Password: [stored]");

    } else {

      say("No WiFi credentials stored.");
    }
  }

  else if (command == "SET WIFI") {

    say("Enter WiFi SSID:");

    while (!Serial.available()) {
      delay(10);
    }

    String ssid =
      Serial.readStringUntil('\n');

    ssid.trim();

    say("Enter WiFi password:");

    while (!Serial.available()) {
      delay(10);
    }

    String password =
      Serial.readStringUntil('\n');

    password.trim();

    if (saveNetworks(ssid, password)) {

      say("WiFi credentials saved.");

      say("Restarting...");

      delay(800);

      ESP.restart();

    } else {

      say("Could not save WiFi credentials.");
    }
  }

  else if (command == "CLEAR WIFI") {

    if (littleFsReady) {

      LittleFS.remove("/networks.txt");
    }

    say("WiFi credentials deleted.");

    say("CSV file preserved.");

    say("Restarting...");

    delay(800);

    ESP.restart();
  }

  else if (command == "RESTART") {

    ESP.restart();
  }

  else {

    say("Unknown command. Type HELP.");
  }
}

// ============================================================
// 32. SETUP
// ============================================================

void setup() {

  Serial.begin(115200);

  Serial.setTimeout(1000);

  delay(1000);

  say("");

  say("==================================");

  say("DATALOGGER9 REMOTE");

  say("THREE ESP8266 MASTER / SLAVE");

  say("UNIVERSAL TIMEZONE");

  say("==================================");

  say("Device ID: " + String(DEVICE_ID));

  say(
    isMaster()
      ? "Storage role: MASTER"
      : "Storage role: SLAVE"
  );

  // ----------------------------------------------------------
  // LITTLEFS
  // ----------------------------------------------------------

  littleFsReady = LittleFS.begin();

  say(
    String("LittleFS mount: ") +
    (littleFsReady ? "OK" : "FAILED")
  );

  if (littleFsReady && isMaster()) {

    if (!ensureCsv(
          LittleFS,
          "/sensor_data.csv"
        )) {

      say("Could not initialize LittleFS CSV.");
    }
  }

  // ----------------------------------------------------------
  // SD CARD: MASTER ONLY
  // ----------------------------------------------------------

  if (isMaster()) {

    SPI.begin();

    sdReady = SD.begin(SD_CS_PIN);

    say(
      String("Master SD card: ") +
      (sdReady ? "READY" : "NOT DETECTED")
    );

    if (
      sdReady &&
      !ensureCsv(SD, "/sensor_data.csv")
    ) {

      say("Could not initialize SD CSV.");

      sdReady = false;
    }

  } else {

    sdReady = false;

    say("Slave: SD card not used.");
  }

  // ----------------------------------------------------------
  // WIFI, NTP AND TIMEZONE
  // ----------------------------------------------------------

  if (connectWiFi()) {

    setupNTP();

    detectTimezone();
  }

  lastTimezoneAttempt = millis();

  showHelp();
}

// ============================================================
// REMOTE WEB COMMANDS (ESP0001 MASTER ONLY)
// ============================================================

void reportRemoteCommandResult(
  const String &commandId,
  bool success,
  unsigned long successfulRows,
  unsigned long failedRows,
  const String &message
) {
  if (WiFi.status() != WL_CONNECTED || commandId.length() == 0) return;

  String body =
    "command_id=" + urlEncode(commandId) +
    "&status=" + String(success ? "completed" : "failed") +
    "&successful=" + String(successfulRows) +
    "&failed=" + String(failedRows) +
    "&message=" + urlEncode(message);

  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  HTTPClient https;
  String url = String(REMOTE_CONTROL_URL) + "?action=result";

  if (!https.begin(client, url)) return;
  https.setTimeout(15000);
  https.addHeader("Content-Type", "application/x-www-form-urlencoded");
  https.addHeader("X-API-Token", ESP_API_TOKEN);
  int code = https.POST(body);
  say("Remote command result HTTP: " + String(code));
  https.end();
}

void pollRemoteUploadCommand() {
  if (!isMaster()) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (uploadRunning || pendingReading || activeCycleId.length() > 0) return;
  if (millis() - lastRemoteCommandPoll < REMOTE_COMMAND_POLL_INTERVAL) return;

  lastRemoteCommandPoll = millis();

  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  HTTPClient https;
  String url = String(REMOTE_CONTROL_URL) + "?action=next";

  if (!https.begin(client, url)) return;
  https.setTimeout(15000);
  https.addHeader("X-API-Token", ESP_API_TOKEN);
  int code = https.GET();
  String response = https.getString();
  https.end();

  if (code != 200) {
    say("Remote command poll HTTP: " + String(code));
    return;
  }

  DynamicJsonDocument doc(512);
  if (deserializeJson(doc, response) != DeserializationError::Ok) return;

  String command = String((const char*)(doc["command"] | "NONE"));
  if (command == "NONE" || command.length() == 0) return;

  String commandId = String((const char*)(doc["command_id"] | ""));
  say("Remote command received: " + command);

  if (command == "UPLOAD_LITTLEFS") {
    uploadCsvFile(false);
  } else if (command == "UPLOAD_SD_CARD") {
    uploadCsvFile(true);
  } else {
    reportRemoteCommandResult(commandId, false, 0, 0, "Unknown command");
    return;
  }

  bool success = (lastUploadFailed == 0 && lastUploadSuccessful > 0);
  String resultMessage = success
    ? "Upload finished successfully"
    : "Upload finished with errors or no records";
  reportRemoteCommandResult(
    commandId,
    success,
    lastUploadSuccessful,
    lastUploadFailed,
    resultMessage
  );
}

// ============================================================
// 33. MAIN LOOP
// ============================================================

void loop() {

  handleSerial();

  // Remote browser commands are checked by ESP0001 only,
  // during idle time between sensor cycles.
  pollRemoteUploadCommand();

  // ----------------------------------------------------------
  // WIFI RECONNECTION
  // ----------------------------------------------------------

  if (WiFi.status() != WL_CONNECTED) {

    if (
      millis() - lastWifiAttempt >=
      WIFI_RETRY_INTERVAL
    ) {

      lastWifiAttempt = millis();

      if (connectWiFi()) {

        setupNTP();

        detectTimezone();

        lastTimezoneAttempt = millis();
      }
    }

    delay(10);

    return;
  }

  // ----------------------------------------------------------
  // TIME CHECK
  // ----------------------------------------------------------

  if (!timeReady) {

    setupNTP();

    delay(10);

    return;
  }

  // ----------------------------------------------------------
  // TIMEZONE REFRESH
  // ----------------------------------------------------------

  unsigned long timezoneInterval =
    timezoneDetected
      ? TIMEZONE_REFRESH_INTERVAL
      : TIMEZONE_RETRY_INTERVAL;

  if (
    millis() - lastTimezoneAttempt >=
    timezoneInterval
  ) {

    lastTimezoneAttempt = millis();

    detectTimezone();
  }

  // ----------------------------------------------------------
  // MASTER CYCLE CONTROL
  // ----------------------------------------------------------

  if (isMaster()) {

    if (
      activeCycleId.length() == 0 &&
      !pendingReading
    ) {

      if (
        lastMasterCycle == 0 ||
        millis() - lastMasterCycle >=
          MASTER_INTERVAL
      ) {

        lastMasterCycle = millis();

        if (startNewCycle()) {

          prepareReading();
        }
      }
    }

  }

  // ----------------------------------------------------------
  // SLAVE CYCLE CONTROL
  // ----------------------------------------------------------

  else {

    if (
      activeCycleId.length() == 0 &&
      !pendingReading &&
      millis() - lastSlavePoll >=
        SLAVE_POLL_INTERVAL
    ) {

      lastSlavePoll = millis();

      if (getMasterCycle()) {

        prepareReading();
      }
    }
  }

  // ----------------------------------------------------------
  // SUBMIT / RETRY SENSOR READING
  // ----------------------------------------------------------

  sendSensorReading();

  // ----------------------------------------------------------
  // MASTER CYCLE RESET
  // ----------------------------------------------------------

  if (
    isMaster() &&
    activeCycleId.length() > 0 &&
    !pendingReading &&
    millis() - lastMasterCycle >=
      MASTER_INTERVAL
  ) {

    activeCycleId = "";
  }

  // ----------------------------------------------------------
  // SLAVE CYCLE RESET
  // ----------------------------------------------------------

  if (
    !isMaster() &&
    activeCycleId.length() > 0 &&
    !pendingReading
  ) {

    activeCycleId = "";
  }

  delay(10);
}

// ============================================================
// END OF DATALOGGER9_REMOTE app.ino
// ============================================================
