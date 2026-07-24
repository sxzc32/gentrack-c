/* adsb_codec.c —— ADSB 报文编解码 */

#include "adsb_codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char *adsb_encode(const AdsbMessage *m)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "flight_plan_id", m->flight_plan_id);
    cJSON_AddStringToObject(root, "icao24", m->icao24);
    cJSON_AddStringToObject(root, "callsign", m->callsign);
    cJSON_AddNumberToObject(root, "lat", m->lat);
    cJSON_AddNumberToObject(root, "lon", m->lon);
    cJSON_AddNumberToObject(root, "alt", m->alt);
    cJSON_AddNumberToObject(root, "vel", m->vel);
    cJSON_AddNumberToObject(root, "heading", m->heading);
    cJSON_AddNumberToObject(root, "vrate", m->vrate);
    cJSON_AddNumberToObject(root, "ts", m->ts);
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

int adsb_decode(const char *json, AdsbMessage *out)
{
    if (!json || !out) return -1;
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_Parse(json);
    if (!root) return -1;
    cJSON *j;
    if ((j = cJSON_GetObjectItem(root, "flight_plan_id"))) out->flight_plan_id = j->valueint;
    if ((j = cJSON_GetObjectItem(root, "icao24")))   snprintf(out->icao24, sizeof(out->icao24), "%s", j->valuestring);
    if ((j = cJSON_GetObjectItem(root, "callsign"))) snprintf(out->callsign, sizeof(out->callsign), "%s", j->valuestring ? j->valuestring : "");
    if ((j = cJSON_GetObjectItem(root, "lat")))     out->lat     = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "lon")))     out->lon     = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "alt")))     out->alt     = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "vel")))     out->vel     = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "heading"))) out->heading = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "vrate")))   out->vrate   = j->valuedouble;
    if ((j = cJSON_GetObjectItem(root, "ts")))      out->ts      = j->valuedouble;
    cJSON_Delete(root);
    return 0;
}

char *adsb_to_asterix(const AdsbMessage *m)
{
    char *buf = malloc(256);
    snprintf(buf, 256, "CAT21;%s;%s;%.6f;%.6f;%.2f;%.2f;%.2f;%.2f;%.3f",
             m->icao24, m->callsign, m->lat, m->lon, m->alt,
             m->vel, m->heading, m->vrate, m->ts);
    return buf;
}

int adsb_from_asterix(const char *s, AdsbMessage *out)
{
    if (!s || !out) return -1;
    memset(out, 0, sizeof(*out));
    if (strncmp(s, "CAT21;", 6) != 0) return -1;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", s);
    char *p = buf + 6;
    char *fields[9];
    int n = 0;
    char *tok = strtok(p, ";");
    while (tok && n < 9) { fields[n++] = tok; tok = strtok(NULL, ";"); }
    if (n < 9) return -1;
    snprintf(out->icao24, sizeof(out->icao24), "%s", fields[0]);
    snprintf(out->callsign, sizeof(out->callsign), "%s", fields[1]);
    out->lat     = atof(fields[2]);
    out->lon     = atof(fields[3]);
    out->alt     = atof(fields[4]);
    out->vel     = atof(fields[5]);
    out->heading = atof(fields[6]);
    out->vrate   = atof(fields[7]);
    out->ts      = atof(fields[8]);
    return 0;
}
