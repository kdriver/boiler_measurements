#include "influx_secrets.h"
//#define INFLUXDB_PORT "1337"
#define INFLUXDB_DATABASE "boiler_measurements"
 //if used with authentication
#define INFLUXDB_USER 
#define INFLUXDB_PASS


const char *influx_host ;
const char *influx_token ;
const char *influx_orgid ;
const char *influx_org ;
const char *influx_bucket ;

String influx_host_s ;
String influx_token_s ;
String influx_orgid_s ;
String influx_org_s ;
String influx_bucket_s ;