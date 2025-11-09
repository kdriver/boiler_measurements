#define INFLUXDB_HOST "http://192.168.0.163:8086"
//#define INFLUXDB_PORT "1337"
#define INFLUXDB_ORG "59edb8553f90a315"
#define INFLUXDB_DATABASE "boiler_measurements"
#define INFLUXDB_TOKEN "dIWPK_EXr7F0oNVXjbHd4it6susM2krNDoMyufZJ8ZSWKReVi8duq76GGJm5jNML3lBKnexcw3zMae4XNvYsmA=="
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