#include <Arduino.h>
#include <wifi_password.h>
#include <ESP8266WiFiMulti.h>
#include <ESP8266mDNS.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPClient.h>
#include <ArduinoJson.h>
#include <ESP_EEPROM.h>
#include <mDNSResolver.h>
#include <new>
#include <ArduinoOTA.h>
ESP8266WiFiMulti wifiMulti;

// these two lines need to be before include StringHandler
enum Command  { Get,Set,Help,Status,Reset};
enum Attribute { OnThreshold,OffThreshold,Debug };

#include <StringHandler.h>
#include <UDPLogger.h>
#include <InfluxDb.h>
#include "influx_stuff.h"


String ldr_name = "boiler_ldr";

//String CONFIG_HOST = "http://piaware.local:9090";
String CONFIG_HOST = "http://192.168.0.163:9090";
String CONFIG_FILE = "/sensors.json";

InfluxDBClient *influx;
Point ldr_on_off("ldr_on_off");
Point ldr_levels("ldr_levels");
Point ldr_events("ldr_events");


#define MDNS_NAME ldr_name

IPAddress logging_server;
UDPLogger *loggit;

const char compile_date[] = __DATE__ " " __TIME__;
WiFiUDP  control;

ESP8266WebServer server(80);
void handleRoot();              // function prototypes for HTTP handlers
String check_thresholds(unsigned int on, unsigned int off);
void handleNotFound();

CommandSet ldr_commands[] = {{"GET",Get,2},{"SET",Set,4} ,{"HELP",Help,1},{"STATUS",Status,1},{"RESET",Reset,1}};
AttributeSet ldr_attributes[] = { {"ON_THRESHOLD",OnThreshold},{"OFF_THRESHOLD",OffThreshold},{"DEBUG",Debug}};

enum BoilerState { boiler_is_off,boiler_is_on};
enum BoilerAction { boiler_switched_on, boiler_switched_off, boiler_no_change};

#define ON_THRESHOLD 400
#define OFF_THRESHOLD 300
#define MAX_LEVEL 1023      // analogRead(A0) range is 0..1023

// 10 seconds
#define TICK_INTERVAL_MS (1000*30)
unsigned long last_tick_ts = millis();

bool DEBUG_ON=false;
bool reset = false;
unsigned int  reset_count = 10;
unsigned long epoch;
unsigned long time_now;
unsigned long since_epoch;

BoilerAction boiler;
BoilerState boiler_status= boiler_is_off;
// raw millis() when the boiler switched on; durations are computed as
// (millis() - boiler_switched_on_ms) so they stay correct across the
// ~49.7 day millis() rollover
unsigned long boiler_switched_on_ms;

// seconds since boot; micros64() does not roll over
unsigned long long uptime_secs(void)
{
  return micros64() / 1000000ULL;
}

unsigned long boiler_on_secs(void)
{
  return (millis() - boiler_switched_on_ms) / 1000;
}

unsigned int min_level = 1023;
unsigned int max_level = 0;
unsigned int current_level = 0;

struct Persistent {
  char     initialised[10];
  unsigned int on_thresh;
  unsigned int off_thresh;
} thresholds;

unsigned int smooth_on = 0;
unsigned int smooth_off = 0;

void report_boiler_status(BoilerState status, unsigned int time_interval)
{

  ldr_on_off.clearFields();

  ldr_on_off.addField("interval",time_interval);
  ldr_on_off.addField("interval_mins",time_interval/60);
  ldr_on_off.addField("interval_secs",time_interval%60);

  if ( status == boiler_is_off )
    ldr_on_off.addField("status","off");
  else
    ldr_on_off.addField("status","on");
  
  ldr_on_off.addField("on_off",status==boiler_is_on?1:0);

  bool answer = influx->writePoint(ldr_on_off);

  if (!answer)
  {
    Serial.print(influx->getLastErrorMessage());
    Serial.print("Failed to send ldr_on_off to influx");
    loggit->send("error sending ldr_on_off to influx");
  }
  else
    loggit->send(ldr_on_off.toLineProtocol());
}
    

void report_ldr_value(String key,float value)
{
  ldr_levels.clearFields();
  ldr_levels.addField(key,value);
  
  bool answer = influx->writePoint(ldr_levels);
  if (!answer)
  {
    String txt;
    txt = influx->getLastErrorMessage();
    txt = ldr_name + " Failed to send to influx " + txt ;
    Serial.println(txt);
    loggit->send(txt);
  }
  else
  {
    String lp = ldr_levels.toLineProtocol();
    loggit->send(lp);
  }
}

// Fetch the InfluxDB settings from the config server (same sensors.json as
// temperature4). Values are copied into the influx_*_s Strings so they stay
// valid after the JSON document goes out of scope. If the fetch or parse
// fails, the compiled-in defaults from influx_secrets.h are kept.
void get_configuration(void)
{
  influx_host_s = INFLUXDB_HOST;
  influx_orgid_s = INFLUXDB_ORG;
  influx_bucket_s = INFLUXDB_DATABASE;
  influx_token_s = INFLUXDB_TOKEN;

  WiFiClient client;
  HTTPClient http;
  http.begin(client, CONFIG_HOST + CONFIG_FILE);
  int httpCode = http.GET();

  if (httpCode != HTTP_CODE_OK)
  {
    String txt = ldr_name + " config fetch failed (" +
                 (httpCode > 0 ? String(httpCode) : http.errorToString(httpCode)) +
                 ") - using compiled-in Influx defaults";
    Serial.println(txt);
    loggit->send(txt);
    http.end();
    return;
  }

  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, http.getString());
  http.end();

  if (error)
  {
    String txt = ldr_name + " config parse failed (" + String(error.c_str()) +
                 ") - using compiled-in Influx defaults";
    Serial.println(txt);
    loggit->send(txt);
    return;
  }

  JsonObject cfg = doc["influx_config"];
  influx_host_s = cfg["host"] | INFLUXDB_HOST;
  influx_orgid_s = cfg["organisationID"] | INFLUXDB_ORG;
  influx_org_s = cfg["organisation"] | "";
  influx_bucket_s = cfg["bucket"] | INFLUXDB_DATABASE;
  influx_token_s = cfg["token"] | INFLUXDB_TOKEN;

  String txt = ldr_name + " config loaded: influx host " + influx_host_s +
               " org " + influx_org_s + " bucket " + influx_bucket_s;
  Serial.println(txt);
  loggit->send(txt);
}

void setup(void){
  char text[100];
  Serial.begin(9600);
  Serial.println("\nI'm alive");
  Serial.flush();
   
  WiFi.begin("cottage", WIFIPASSWORD);
  // Wait for connection
  while (WiFi.status() != WL_CONNECTED) {
    delay(100);
    Serial.print(".");
  }
  //logging_server = MDNS.queryHost("piaware");
  //Serial.println(logging_server.toString());

  ldr_on_off.addTag("sensor",ldr_name);
  ldr_levels.addTag("sensor",ldr_name);

#ifdef ESP32
  logging_server = MDNS.queryHost("piaware");
#else
  {
    // The resolver keeps its own copy of the WiFiUDP socket bound to the
    // mDNS port (5353) for as long as it exists, which stops MDNS.begin() -
    // and therefore boiler_ldr.local and OTA discovery - from starting, so
    // it is destroyed once the lookup is done.
    // mDNSResolver never initialises its private 'init' flag, so it only
    // works from zeroed memory (as a global it got that for free). calloc
    // + placement new gives it zeroed memory with a lifetime we control.
    WiFiUDP resolver_udp;
    void *mem = calloc(1, sizeof(mDNSResolver::Resolver));
    if (mem)
    {
      auto *resolver = new (mem) mDNSResolver::Resolver(resolver_udp);
      logging_server = resolver->search("piaware.local");
      resolver->~Resolver();
      free(mem);
    }
  }
#endif
 
  loggit = new UDPLogger(logging_server,(unsigned short int)8788);
  loggit->init(MDNS_NAME);
  
  String address = WiFi.localIP().toString();
  Serial.println(""); 
  Serial.println("Built on " + String(compile_date)+ "\n");
  Serial.print("Connected to cottage : IP Address ");
  Serial.println(address);

  if (MDNS.begin(ldr_name)) {              // Start the mDNS responder for esp8266.local
      Serial.println("mDNS responder started for host " + ldr_name );
    } else {
      Serial.println("Error setting up MDNS responder!");
  }
  get_configuration();
  influx = new InfluxDBClient(influx_host_s, influx_orgid_s, influx_bucket_s, influx_token_s);

  String txt;
  if ( influx->validateConnection() ) 
      txt ="Influx Connection validated";
  else
       txt = "Influx Connection failed ";


  Serial.println(txt);
  loggit->send(txt);

  // Record the restart so a reboot mid-burn shows up as a gap in the data
  // rather than an unexplained extra "on" with no preceding "off".
  ldr_events.addField("event", "startup");
  ldr_events.addField("reset_reason", ESP.getResetReason());
  ldr_events.addField("build", compile_date);
  if (!influx->writePoint(ldr_events))
  {
    txt = ldr_name + " Failed to send startup event to influx " + influx->getLastErrorMessage();
    Serial.println(txt);
    loggit->send(txt);
  }
  else
    loggit->send(ldr_events.toLineProtocol());

  ArduinoOTA.setHostname(ldr_name.c_str());
#ifdef OTA_PASSWORD
  ArduinoOTA.setPassword(OTA_PASSWORD);
#endif
  ArduinoOTA.onStart([]() { loggit->send(ldr_name + " OTA update starting"); });
  ArduinoOTA.onError([](ota_error_t error) { loggit->send(ldr_name + " OTA error " + String(error)); });
  ArduinoOTA.begin(false);   // mDNS is already started above

  epoch = millis()/1000;
  server.on("/", handleRoot);               // Call the 'handleRoot' function when a client requests URI "/"
  server.onNotFound(handleNotFound);        // When a client requests an unknown URI (i.e. something other than "/"), call function "handleNotFound" ss
  server.begin(); 

  EEPROM.begin(sizeof(thresholds));

  EEPROM.get(0,thresholds);

  thresholds.initialised[3] = 0;

  if ( strcmp("YES",thresholds.initialised) )
  {
    Serial.println("Flash not initialised - set default parameters ");
    thresholds.on_thresh = ON_THRESHOLD;
    thresholds.off_thresh = OFF_THRESHOLD;
    strcpy(thresholds.initialised,"YES");
    EEPROM.put(0,thresholds);
    EEPROM.commit();
  }
  EEPROM.get(0,thresholds);

  // A bad pair could have been saved by older firmware, which did not
  // validate SET - fall back to the defaults rather than run with it.
  String problem = check_thresholds(thresholds.on_thresh, thresholds.off_thresh);
  if (problem.length())
  {
    String txt = ldr_name + " stored thresholds invalid (" + problem + ") - resetting to defaults";
    Serial.println(txt);
    loggit->send(txt);
    thresholds.on_thresh = ON_THRESHOLD;
    thresholds.off_thresh = OFF_THRESHOLD;
    EEPROM.put(0,thresholds);
    EEPROM.commit();
  }
  sprintf(text,"on threshold=%d , off_threshold=%d\n",thresholds.on_thresh,thresholds.off_thresh);
  Serial.print(text);

  // Tell the database we are starting up

  int udp = control.begin(8788);
  Serial.println("start UDP server on port 8788 " + String(udp)); 

}
// true if the string is a plain non-negative integer (digits only)
bool is_number(const char *s)
{
  if (*s == 0)
    return false;
  for (; *s; s++)
    if (!isdigit((unsigned char)*s))
      return false;
  return true;
}

// The on threshold must be above the off threshold, otherwise the
// hysteresis between them is lost and the state can flap.
// Returns an empty string if the pair is valid, else the reason.
String check_thresholds(unsigned int on, unsigned int off)
{
  if (on > MAX_LEVEL || off > MAX_LEVEL)
    return "thresholds must be 0.." + String(MAX_LEVEL);
  if (on <= off)
    return "ON_THRESHOLD (" + String(on) + ") must be greater than OFF_THRESHOLD (" + String(off) + ")";
  return "";
}

String command(String command)
{
  command.toUpperCase();
  StringHandler sh(command.c_str(),sizeof(ldr_commands)/sizeof(CommandSet),ldr_commands,sizeof(ldr_attributes)/sizeof(AttributeSet),ldr_attributes);
  int toks;
  toks = sh.tokenise();

  if ( toks == 0 )
    return String("no command");

  if ( sh.validate() == false )
  {
    Serial.println("Invalid command with " + String(toks) + "tokens  : " + command);
    return String("Invalid command ") + command;
  }
 
  String answer;
  switch ( sh.get_command() )
  {
    case Get:
      {
        switch(sh.get_attribute())
        {
          case OnThreshold:
            answer = "On Threshold : " + String(thresholds.on_thresh);
          break;
          case OffThreshold:
            answer = "Off Threshold : " + String(thresholds.off_thresh);
          break;
           case Debug:
            answer = "DEBUG_ON : " + String(DEBUG_ON);
          break;
          default:
            answer = "Unknown attribute " + String(sh.get_token(2));
          break;
        }
      }
    break;
    case Set:
    {
      // SET <attribute> = <value> : the value is the 4th token
      const char *value_token = sh.get_token(3);
      if (!is_number(value_token))
      {
        answer = "Invalid value '" + String(value_token) + "' - must be a number 0.." + String(MAX_LEVEL);
        break;
      }
      unsigned int value = sh.get_value();
      String problem;
      switch(sh.get_attribute())
          {
            case OnThreshold:
              problem = check_thresholds(value, thresholds.off_thresh);
              if (problem.length())
              {
                answer = "On Threshold not changed: " + problem;
                break;
              }
              thresholds.on_thresh = value;
              EEPROM.put(0,thresholds);
              EEPROM.commit();
              answer = "On Threshold set to " + String(thresholds.on_thresh);
            break;
            case OffThreshold:
              problem = check_thresholds(thresholds.on_thresh, value);
              if (problem.length())
              {
                answer = "Off Threshold not changed: " + problem;
                break;
              }
              thresholds.off_thresh = value;
              EEPROM.put(0,thresholds);
              EEPROM.commit();
              answer = "Off Threshold set to " + String(thresholds.off_thresh);
            break;
            case Debug:
              if ( value == 0 )
                DEBUG_ON = false;
              else
                DEBUG_ON = true;
              answer = "DEBUG_ON set to " + String(DEBUG_ON);
            break;
            default:
              answer = "Unknown attribute " + String(sh.get_token(2));
            break;
          }
    }
    break;
    case Reset:
        answer = "Resetting in 5 seconds ";
        reset = true;
        reset_count = 10;
    break;
    case Status:
  
      if ( boiler_status == boiler_is_on)
      {
        answer = "Boiler has been ON for " + String(boiler_on_secs()) + " seconds\nCurrent level " + String(current_level) + "\n";
      }
      else
      {
        answer = "Boiler is OFF ,  Current level " + String(current_level) + " , ";
        
      }
      
      answer = answer + "On Threshold : " + String(thresholds.on_thresh) + "\n";
      answer = answer + "Off Threshold : " + String(thresholds.off_thresh) + "\n";
      answer = answer + "Running for " + String((unsigned long)uptime_secs()) + " seconds ( " + String((unsigned long)(uptime_secs()/3600)) + " hours ) ";
    break;
    case Help:
    answer = "Commands ( ";
      for ( unsigned int i = 0 ; i < sizeof(ldr_commands)/sizeof(CommandSet); i++ )
      {
        if ( i )
          answer = answer + " | " + ldr_commands[i].cmd ;
        else
          answer = answer + ldr_commands[i].cmd ;
      }
      answer = answer + " ) , Attributes ( ";
      for ( unsigned int i = 0 ; i < sizeof(ldr_attributes)/sizeof(AttributeSet); i++ )
      {
        if ( i )
          answer = answer + " | " + ldr_attributes[i].attr ;
        else
          answer = answer + ldr_attributes[i].attr  ;
      }
      answer = answer + " ) \n";
        
    break;
  }
  return answer;
  
   
}
void handleUDPPackets(void) {
  char packet[500];
  int cb = control.parsePacket();
  String text;
  if (cb) {
    int length;
    length  = control.read(packet, sizeof(packet));
    String myData = "";
    for(int i = 0; i < length; i++) {
      myData += (char)packet[i];
    }
    Serial.println(myData);
    text = command(myData);
   
    control.beginPacket(control.remoteIP(),control.remotePort());
    String answer = ldr_name + " ldr > " + text + "\n";
    control.write(answer.c_str() );
    control.endPacket();

  }
}

void loop() {

  unsigned long int current_ts;

  delay(500);

  if ( reset == true )
  {
    reset_count = reset_count - 1;
    Serial.print("count down to reset ");
    Serial.println(reset_count);
    if ( reset_count == 0 )
    {
      ESP.reset();
    }
  }
  MDNS.update();
  ArduinoOTA.handle();

  handleUDPPackets();

  unsigned int a0pin ;
    
  a0pin = analogRead(A0);

  current_level = a0pin;

  if ( a0pin > max_level )
    max_level = a0pin;
  if ( a0pin < min_level )
    min_level = a0pin;

   current_ts = millis();

if ( (current_ts - last_tick_ts)>TICK_INTERVAL_MS)
 {
  last_tick_ts = current_ts;
  report_ldr_value("level",(float)current_level);
  String my_text = ldr_name + " current " + String(current_level) + " max " + String(max_level) + " min " + String(min_level );
  loggit->send(my_text);
  Serial.println(my_text);
 }
  boiler = boiler_no_change;

  if ( (boiler_status == boiler_is_off ) && (a0pin > thresholds.on_thresh) )
  {
      smooth_on = smooth_on + 1 ;
      if ( smooth_on == 3 )
      {
         boiler = boiler_switched_on;
         smooth_off = 0;
      }
  }
  else
  {
    smooth_on = 0;
  }

if ( (boiler_status == boiler_is_on ) && (a0pin <  thresholds.off_thresh ) )
  {
      smooth_off = smooth_off + 1 ;
      if ( smooth_off == 3 )
      {
         boiler = boiler_switched_off;
         smooth_on = 0;
      }
  }
  else
  {
    smooth_off = 0;
  }

  switch(boiler)
  {
    case boiler_no_change:
    break;
    case boiler_switched_on:
      Serial.println("Boiler switched on");
      loggit->send("Boiler switched on");
      boiler_switched_on_ms = millis();
      boiler_status = boiler_is_on;
      report_boiler_status(boiler_is_on,0);
    break;
    case boiler_switched_off:
      if ( boiler_status == boiler_is_on )
      {
        unsigned long boiler_on_for = boiler_on_secs();
        String txt = "Boiler switched off after " ;
        txt += boiler_on_for;
        txt += " seconds , boiler switched OFF ";
        loggit->send(txt);
        Serial.println(txt);
        boiler_status=boiler_is_off;
        report_boiler_status(boiler_is_off,boiler_on_for);
      }
    break;
    default:
      Serial.println("ERROR - Default case in Boiler switch\n");
  }

  server.handleClient(); 

}
void handleRoot() {
  String document;
  document = "<html><head> <meta http-equiv=\"refresh\" content=\"20\"></head><body><p>Current level ";
  document = document +  String(current_level,DEC);
  document = document +  "</p><p> Boiler status ";
  document = document + String((boiler_status == boiler_is_on) ? "ON"  : "OFF");
  document = document + "</p>Up and running for " + String((unsigned long)(uptime_secs()/3600)) + " hours </p>";
  document = document + "</body></</html>";

  
   server.send(200, "text/html",  document );   // Send HTTP status 200 (Ok) and send some text to the browser/client
}

void handleNotFound(){
  server.send(404, "text/plain", "404: Not found"); // Send HTTP status 404 (Not Found) when there's no handler for the URI in the request
}
