
#define NAME "Adams Bedroom"

#define BLUE_LED 2

#if defined(ESP32)
#define ONE_WIRE_BUS 4
#include <WiFi.h>
#include <ESPmDNS.h>

#define DEVICE "ESP32"
#define DHTPIN 2

#elif defined(ESP8266)

#define ONE_WIRE_BUS D2
#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>

#define DEVICE "ESP8266"
#define DHTPIN D4


#endif


#include <HTTPClient.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include "wifi_password.h"
#include "UDPLogger.h"
#include <InfluxDbClient.h>
#include <ArduinoJson.h>
#include <Adafruit_Sensor.h>
#include <DHT.h>
#include <DHT_U.h>
#define DHTTYPE    DHT11

DHT_Unified dht(DHTPIN, DHTTYPE);

//String CONFIG_HOST = "http://piaware.local:9090";
String CONFIG_HOST = "http://192.168.0.163:9090";
String CONFIG_FILE = "/sensors.json";
HTTPClient http;

bool deep_sleep = true;
#define US 1000000
unsigned long sleep_for = 300 * US; // 300 seconds - 5 minutes.

Point temperature(NAME);

const char compile_date[] = __DATE__ " " __TIME__;

#include "influx_stuff.h"

InfluxDBClient *influx;
OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature DS18B20(&oneWire);
IPAddress logging_server;

bool reset = false;
unsigned long int reset_time;

const char *ssid = "cottage";        // your WiFi Name
const char *password = WIFIPASSWORD; // Your Wifi Password

UDPLogger *loggit;

// Cache the AP's channel + BSSID across deep sleep so the next boot can
// connect directly instead of doing a full channel scan. This is the
// standard ESP8266/ESP32 "fast reconnect" trick and typically cuts
// connect time from several seconds down to well under a second.
#if defined(ESP8266)
struct WifiRtcData
{
  uint32_t magic;
  uint8_t channel;
  uint8_t bssid[6];
};
const uint32_t WIFI_RTC_MAGIC = 0x57494649; // "WIFI"

bool loadWifiRtcData(WifiRtcData &data)
{
  ESP.rtcUserMemoryRead(0, (uint32_t *)&data, sizeof(data));
  return data.magic == WIFI_RTC_MAGIC;
}

void saveWifiRtcData(uint8_t channel, const uint8_t *bssid)
{
  WifiRtcData data;
  data.magic = WIFI_RTC_MAGIC;
  data.channel = channel;
  memcpy(data.bssid, bssid, 6);
  ESP.rtcUserMemoryWrite(0, (uint32_t *)&data, sizeof(data));
}
#elif defined(ESP32)
RTC_DATA_ATTR uint8_t rtc_wifi_channel = 0;
RTC_DATA_ATTR uint8_t rtc_wifi_bssid[6] = {0, 0, 0, 0, 0, 0};
RTC_DATA_ATTR bool rtc_wifi_valid = false;
#endif

void connect_to_wifi()
{
  WiFi.persistent(false); // avoid a flash write on every boot; credentials are compiled in
  WiFi.mode(WIFI_STA);

  bool haveCachedAp = false;

#if defined(ESP8266)
  WifiRtcData rtcData;
  haveCachedAp = loadWifiRtcData(rtcData);
  if (haveCachedAp)
    WiFi.begin(ssid, password, rtcData.channel, rtcData.bssid, true);
#elif defined(ESP32)
  haveCachedAp = rtc_wifi_valid;
  if (haveCachedAp)
    WiFi.begin(ssid, password, rtc_wifi_channel, rtc_wifi_bssid, true);
#endif

  if (!haveCachedAp)
    WiFi.begin(ssid, password);

  const unsigned long FAST_TIMEOUT_MS = 3000;
  const unsigned long FULL_TIMEOUT_MS = 10000;
  unsigned long start = millis();
  bool triedFullScan = !haveCachedAp;

  while (WiFi.status() != WL_CONNECTED)
  {
    delay(100);
    Serial.print(".");
    unsigned long elapsed = millis() - start;
    if (!triedFullScan && elapsed > FAST_TIMEOUT_MS)
    {
      // Cached channel/BSSID didn't work (AP likely roamed) - fall back to a full scan
      Serial.println("\nFast reconnect failed, falling back to full scan");
      WiFi.disconnect();
      WiFi.begin(ssid, password);
      triedFullScan = true;
      start = millis();
    }
    else if (triedFullScan && elapsed > FULL_TIMEOUT_MS)
    {
      Serial.println("\nCan't connect to WiFi");
      delay(1000);
      ESP.restart();
    }
  }
  Serial.println();

#if defined(ESP8266)
  saveWifiRtcData(WiFi.channel(), WiFi.BSSID());
#elif defined(ESP32)
  rtc_wifi_channel = WiFi.channel();
  memcpy(rtc_wifi_bssid, WiFi.BSSID(), 6);
  rtc_wifi_valid = true;
#endif

  Serial.print("Connected to WiFi, IP address: ");
  Serial.println(WiFi.localIP());
  delay(10);

  if (!MDNS.begin(NAME))
    Serial.println("Error setting up MDNS responder!");
  else
    Serial.println("mDNS responder started");

  delay(10);
  // Add service to MDNS-SD
  MDNS.addService("http", "tcp", 80);

  delay(10);
  logging_server = IPAddress(192, 168, 0, 163);
  loggit = new UDPLogger(logging_server, (unsigned short int)8788);
  loggit->init(NAME);
}

void send_measurement(float value, float humidity = -1)
{
  temperature.clearFields();
  // Report RSSI of currently connected network
  temperature.addField("rssi", WiFi.RSSI());
  temperature.addField("temp", value);
  if (humidity != -1)
  {
    temperature.addField("humidity", humidity);
  }

  bool answer = influx->writePoint(temperature);

  if (!answer)
  {
    Serial.print(influx->getLastErrorMessage());
    Serial.print("Failed to send temp/humidity to influx");
    loggit->send("error sending the temp/humidity to influx");
  }
  else
    loggit->send(temperature.toLineProtocol());
}

float current_temp = 0.0;

// DS18B20 code
#define MAX_TEMP_RETRIES 20
float getTemperature()
{
  float temp;
  int counter = 0;

  do
  {
    DS18B20.requestTemperatures();
    temp = DS18B20.getTempCByIndex(0);
    delay(100);
    counter = counter + 1;
  } while ((temp == 85.0 || temp == (-127.0)) && counter < MAX_TEMP_RETRIES);

  if (temp == 85.0 || temp == (-127.0))
  {
    Serial.println("Failed to read DS18B20 temperature after retries");
    loggit->send("error reading DS18B20 temperature after retries");
  }
  else
  {
    Serial.print(temp);
    Serial.println(" degrees C");
  }
  return temp;
}
float getHumidity() {
  
  sensors_event_t event;
  dht.temperature().getEvent(&event);
  if (isnan(event.temperature)) {
    Serial.println(F("Error reading temperature!"));
  }
  else {
    Serial.print(F("Temperature: "));
    Serial.print(event.temperature);
    Serial.println(F("°C"));
  }
  // Get humidity event and print its value.
  dht.humidity().getEvent(&event);
  if (isnan(event.relative_humidity)) {
    Serial.println(F("Error reading humidity!"));
  }
  else {
    Serial.print(F("Humidity: "));
    Serial.print(event.relative_humidity);
    Serial.println(F("%"));
  }
 return event.relative_humidity;
}

void flash_the_LED()
{
  digitalWrite(BLUE_LED, LOW);
  delay(100);
  digitalWrite(BLUE_LED, HIGH);
  delay(100);
  digitalWrite(BLUE_LED, LOW);
}

void get_configuration(void)
{
  // Compiled-in defaults, used if the config server can't be reached or parsed.
  influx_host_s = INFLUXDB_HOST;
  influx_token_s = INFLUXDB_TOKEN;
  influx_orgid_s = INFLUXDB_ORG;
  influx_bucket_s = INFLUXDB_DATABASE;

  WiFiClient client;
  http.begin(client, CONFIG_HOST + CONFIG_FILE); // HTTP
  int httpCode = http.GET();
  // httpCode will be negative on error
  if (httpCode > 0)
  {
    // file found at server
    if (httpCode == HTTP_CODE_OK)
    {
      String payload = http.getString();
      // Serial.println(payload);
      StaticJsonDocument<1000> buffer;

      DeserializationError error = deserializeJson(buffer, payload);
      if (error)
      {
        Serial.println(F("Failed to read file, using default configuration"));
        Serial.println(error.c_str());
        return;
      }
      // else
      //   Serial.println("decoded ok");

      JsonArray sensors_list = buffer["sensors"].as<JsonArray>();
     
      char the_text_buffer[500];

      // const char * name = buffer["sensors"][0]["name"];
      // Serial.println("First name is");
      // Serial.println(name);
      // Serial.print("list size ");
      bool found = false;
      for (JsonObject sensor : sensors_list)
      {
        const char *n;
        n = sensor["name"];
        // Serial.println(n);
        if (strcmp(n, NAME) == 0)
        {
          found = true;
          deep_sleep = strcmp(sensor["sleep"], "true") == 0;
          sleep_for = ((int)sensor["interval"]) * US;
          sprintf(the_text_buffer, "Match! Found my config for %s Deep sleep = %s for %d seconds", NAME, deep_sleep ? "true" : "false", sleep_for / US);
          // Serial.print(the_text_buffer);
          loggit->send(the_text_buffer);
        }
      }

      if (found == false)
      {
        deep_sleep = true;
        sleep_for = 300 * US; // 5mins
        loggit->send("No config found - defaults used");
        Serial.print("No config found - defaults used for ");
        Serial.println(NAME);
        }
      
      // Copy into Strings: the JSON buffer is freed when this function returns.
      JsonObject cfg = buffer["influx_config"];
      influx_host_s = cfg["host"] | INFLUXDB_HOST;
      influx_token_s = cfg["token"] | INFLUXDB_TOKEN;
      influx_orgid_s = cfg["organisationID"] | INFLUXDB_ORG;
      influx_org_s = cfg["organisation"] | "";
      influx_bucket_s = cfg["bucket"] | INFLUXDB_DATABASE;

      Serial.println("Influx Config:");
      Serial.print(" host is         : ");
      Serial.println(influx_host_s);
      Serial.print(" orgID is        : ");
      Serial.println(influx_orgid_s);
      Serial.print(" organisation is : ");
      Serial.println(influx_org_s);
      Serial.print(" bucket is       : ");
      Serial.println(influx_bucket_s);
    }
    else
    {
      // HTTP header has been send and Server response header has been handled
      Serial.printf("[HTTP] GET... code: %d\n", httpCode);
    }
  }
  else
  {
    Serial.printf("[HTTP] GET... failed, error: %s\n", http.errorToString(httpCode).c_str());
  }

  http.end();
}
void setup()
{

  Serial.begin(9600);
  delay(10);
  pinMode(ONE_WIRE_BUS, INPUT_PULLUP);
  pinMode(BLUE_LED, OUTPUT);

  String influx_url;


  Serial.println();
  Serial.println();
  Serial.print("Connecting to ");
  Serial.println(ssid);

  connect_to_wifi();

  get_configuration();

  influx = new InfluxDBClient(influx_host_s, influx_orgid_s, influx_bucket_s, influx_token_s);

  Serial.println("Built on " + String(compile_date));
  Serial.print("InfluxDB URL ");
  Serial.println(influx_host_s);

  if (influx->validateConnection())
  {
    Serial.print("Connected to InfluxDB: ");
    Serial.println(influx->getServerUrl());
  }
  else
  {
    Serial.print("InfluxDB connection failed: ");
    Serial.println(influx->getLastErrorMessage());
  }

  DS18B20.begin();
  dht.begin();
  sensors_event_t event;
  dht.temperature().getEvent(&event);
  if (isnan(event.temperature)) {
    Serial.println(F("Error reading temperature!"));
  }
  else {
    Serial.print(F("DHT Temperature: "));
    Serial.print(event.temperature);
    Serial.println(F("°C"));
  }
  // Get humidity event and print its value.
  dht.humidity().getEvent(&event);
  if (isnan(event.relative_humidity)) {
    Serial.println(F("Error reading humidity!"));
  }
  else {
    Serial.print(F("DHT Humidity: "));
    Serial.print(event.relative_humidity);
    Serial.println(F("%"));
  }


  float temperatureC = getTemperature();
  float humidity = getHumidity();
  send_measurement(temperatureC, humidity);

  flash_the_LED();
  // end of code
}

unsigned long old_time = 0;
void loop()
{
  if (deep_sleep)
  {
#ifdef ESP32
    esp_sleep_enable_timer_wakeup(sleep_for);
    Serial.flush();
    esp_deep_sleep_start();
#else
    ESP.deepSleep(sleep_for);
#endif
  }
  else
  {
#ifndef ESP32
    MDNS.update();
#endif
    unsigned long now = millis();
    if ((now - old_time) > 10000)
    {
#ifndef ESP32
      MDNS.announce();
#endif
      old_time = now;
      flash_the_LED();
      float temperatureC = getTemperature();
      float humidity = getHumidity();
      send_measurement(temperatureC, humidity);
    }
  }
}
