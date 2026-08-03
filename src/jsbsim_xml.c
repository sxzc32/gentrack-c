/* jsbsim_xml.c —— gentrack 飞行计划 → JSBSim XML 脚本生成器
 *
 * 将 SimPlanCtx(航点/速度/高度) 转换为 JSBSim 可执行的 XML:
 *   - reset.xml:  初始状态(经纬度/高度/速度/航向)
 *   - script.xml: 运行脚本(含 <input> 调度端口 + <output> UDP遥测 + 航点事件)
 *
 * 依赖: geo_shared.h(gc_distance, bearing, route_length) 做几何计算
 */

#include "jsbsim_xml.h"
#include "geo_shared.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* ---------- 动态字符串构建器 ---------- */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} sbuf_t;

static void sbuf_init(sbuf_t *s)
{
    s->cap  = 8192;
    s->data = malloc(s->cap);
    s->len  = 0;
    s->data[0] = '\0';
}

static void sbuf_printf(sbuf_t *s, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) return;

    size_t need = s->len + (size_t)n + 1;
    if (need > s->cap) {
        while (s->cap < need) s->cap *= 2;
        s->data = realloc(s->data, s->cap);
    }

    va_start(ap, fmt);
    vsnprintf(s->data + s->len, s->cap - s->len, fmt, ap);
    va_end(ap);
    s->len += (size_t)n;
}

/* ---------- 单位转换 ---------- */

#define KM_H_TO_KTS  0.539957   /* km/h → knots */
#define M_TO_FT      3.28084    /* 米 → 英尺 */
#define KM_H_TO_M_S  0.277778   /* km/h → m/s */

/* ---------- 生成 reset.xml ---------- */

static char *build_reset_xml(const SimPlanCtx *plan)
{
    double lat   = plan->wps[0].lat;
    double lon   = plan->wps[0].lon;
    double alt_m = (plan->flight_altitude > 0) ? (double)plan->flight_altitude : plan->wps[0].alt;
    double spd_kts = (plan->flight_speed > 0) ? plan->flight_speed * KM_H_TO_KTS : 150.0;

    /* 初始航向: WP[0] → WP[1] 的方位角 */
    double hdg = 0.0;
    if (plan->n_wp >= 2)
        hdg = bearing(plan->wps[0].lat, plan->wps[0].lon,
                      plan->wps[1].lat, plan->wps[1].lon);

    sbuf_t sb;
    sbuf_init(&sb);
    sbuf_printf(&sb,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<initialize name=\"reset\">\n"
        "  <latitude unit=\"DEG\">%.6f</latitude>\n"
        "  <longitude unit=\"DEG\">%.6f</longitude>\n"
        "  <altitude unit=\"M\">%.1f</altitude>\n"
        "  <vc unit=\"KTS\">%.1f</vc>\n"
        "  <heading unit=\"DEG\">%.1f</heading>\n"
        "</initialize>\n",
        lat, lon, alt_m, spd_kts, hdg);

    return sb.data;
}

/* ---------- 生成 script.xml ---------- */

static char *build_script_xml(const SimPlanCtx *plan,
                              const char *aircraft_name,
                              int tcp_input_port,
                              const char *udp_host, int udp_port, int rate_hz)
{
    double spd_ms = (plan->flight_speed > 0) ? plan->flight_speed * KM_H_TO_M_S : 40.0;
    double alt_ft = ((plan->flight_altitude > 0) ? (double)plan->flight_altitude : plan->wps[0].alt) * M_TO_FT;
    double spd_kts = (plan->flight_speed > 0) ? plan->flight_speed * KM_H_TO_KTS : 150.0;

    /* 初始航向 */
    double init_hdg = 0.0;
    if (plan->n_wp >= 2)
        init_hdg = bearing(plan->wps[0].lat, plan->wps[0].lon,
                           plan->wps[1].lat, plan->wps[1].lon);

    /* 总航程与总时长 */
    double total_dist = route_length(plan->wps, plan->n_wp);
    double duration   = total_dist / spd_ms + 120.0;  /* 额外120秒余量 */
    if (duration < 300.0) duration = 300.0;

    /* 油门估计: 0.75 为通用巡航值 */
    double throttle = 0.75;

    sbuf_t sb;
    sbuf_init(&sb);

    /* 头部 */
    sbuf_printf(&sb,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<runscript xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\"\n"
        "           xsi:noNamespaceSchemaLocation=\"http://jsbsim.sf.net/JSBSimRunscript.xsd\"\n"
        "           name=\"gentrack-plan-%d\">\n"
        "  <description>%s %s</description>\n"
        "  <use aircraft=\"%s\" initialize=\"reset\"/>\n"
        "  <input type=\"SOCKET\" port=\"%d\"/>\n"
        "  <run start=\"0\" end=\"%.0f\" dt=\"0.008333\">\n",
        plan->plan_id,
        plan->callsign[0] ? plan->callsign : "N/A",
        plan->plan_name[0] ? plan->plan_name : "",
        aircraft_name,
        tcp_input_port,
        duration);

    /* 初始设置事件: 油门 + 高度保持 + 航向保持 + 速度保持 */
    sbuf_printf(&sb,
        "    <event name=\"init_cruise\">\n"
        "      <description>初始巡航设置</description>\n"
        "      <condition> simulation/sim-time-sec &gt;= 0 </condition>\n"
        "      <set name=\"fcs/throttle-cmd-norm[0]\" value=\"%.2f\"/>\n"
        "      <set name=\"ap/altitude_setpoint\" value=\"%.1f\"/>\n"
        "      <set name=\"ap/altitude_hold\" value=\"1\"/>\n"
        "      <set name=\"ap/heading_setpoint\" value=\"%.1f\"/>\n"
        "      <set name=\"ap/heading_hold\" value=\"1\"/>\n"
        "      <set name=\"ap/speed_setpoint\" value=\"%.1f\"/>\n"
        "      <set name=\"ap/speed_hold\" value=\"1\"/>\n"
        "      <notify/>\n"
        "    </event>\n",
        throttle, alt_ft, init_hdg, spd_kts);

    /* 航点导航事件: 从 WP[1] 开始, 每个航点生成一个转向事件 */
    double cum_dist = 0.0;  /* 累计距离(米) */
    double cum_time = 0.0;  /* 累计时间(秒) */

    for (int i = 1; i < plan->n_wp; i++) {
        double seg_dist = gc_distance(plan->wps[i-1].lat, plan->wps[i-1].lon,
                                      plan->wps[i].lat, plan->wps[i].lon);
        cum_dist += seg_dist;
        cum_time  = cum_dist / spd_ms;

        double hdg = bearing(plan->wps[i-1].lat, plan->wps[i-1].lon,
                             plan->wps[i].lat, plan->wps[i].lon);
        double wp_alt_ft = plan->wps[i].alt * M_TO_FT;

        /* 航点事件: 转向 + 高度调整 */
        sbuf_printf(&sb,
            "    <event name=\"wp_%d\">\n"
            "      <description>导航至航点%d (%.6f, %.6f)</description>\n"
            "      <condition> simulation/sim-time-sec &gt;= %.1f </condition>\n"
            "      <set name=\"ap/heading_setpoint\" value=\"%.1f\" action=\"FG_RAMP\" tc=\"3.0\"/>\n"
            "      <set name=\"ap/heading_hold\" value=\"1\"/>\n"
            "      <set name=\"ap/altitude_setpoint\" value=\"%.1f\" action=\"FG_RAMP\" tc=\"5.0\"/>\n"
            "      <set name=\"ap/altitude_hold\" value=\"1\"/>\n"
            "      <notify/>\n"
            "    </event>\n",
            i, i, plan->wps[i].lat, plan->wps[i].lon,
            cum_time, hdg, wp_alt_ft);
    }

    /* 关闭 <run> */
    sbuf_printf(&sb, "  </run>\n");

    /* UDP 遥测输出配置 */
    sbuf_printf(&sb,
        "  <output name=\"%s\" type=\"SOCKET\" port=\"%d\" protocol=\"UDP\" rate=\"%d\">\n"
        "    <property> simulation/sim-time-sec </property>\n"
        "    <property> position/lat-geod-deg </property>\n"
        "    <property> position/long-gc-deg </property>\n"
        "    <property> position/h-sl-meters </property>\n"
        "    <property> velocities/vc-kts </property>\n"
        "    <property> velocities/vtrue-kts </property>\n"
        "    <property> attitude/psi-deg </property>\n"
        "    <property> attitude/theta-deg </property>\n"
        "    <property> attitude/phi-deg </property>\n"
        "    <property> velocities/v-north-fps </property>\n"
        "    <property> velocities/v-east-fps </property>\n"
        "    <property> velocities/v-down-fps </property>\n"
        "  </output>\n"
        "</runscript>\n",
        udp_host, udp_port, rate_hz);

    return sb.data;
}

/* ---------- 公共接口 ---------- */

void jsbsim_xml_bundle_free(JsbsimXmlBundle *b)
{
    if (!b) return;
    free(b->aircraft);
    free(b->reset);
    free(b->output);
    free(b->script);
    b->aircraft = b->reset = b->output = b->script = NULL;
}

int jsbsim_xml_build(const SimPlanCtx *plan,
                     const char *aircraft_name,
                     int tcp_input_port,
                     const char *udp_host, int udp_port, int rate_hz,
                     JsbsimXmlBundle *out)
{
    if (!plan || !aircraft_name || !udp_host || !out)
        return -1;
    if (plan->n_wp < 1)
        return -1;
    if (tcp_input_port <= 0 || udp_port <= 0)
        return -1;

    memset(out, 0, sizeof(*out));

    /* reset.xml: 初始状态 */
    out->reset = build_reset_xml(plan);
    if (!out->reset) return -1;

    /* script.xml: 运行脚本(含 input/output 内嵌) */
    out->script = build_script_xml(plan, aircraft_name, tcp_input_port,
                                    udp_host, udp_port, rate_hz);
    if (!out->script) {
        jsbsim_xml_bundle_free(out);
        return -1;
    }

    /* output.xml 和 aircraft.xml 为 NULL:
     * - output 配置已内嵌在 script.xml 的 <output> 元素中
     * - aircraft 使用 JSBSim 内置机型(<use aircraft="...">) */
    out->output   = NULL;
    out->aircraft = NULL;

    return 0;
}
