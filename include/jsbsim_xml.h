#ifndef GENTRACK_JSBSIM_XML_H
#define GENTRACK_JSBSIM_XML_H

/* jsbsim_xml.h —— gentrack 飞行计划 → JSBSim XML 脚本生成器
 *
 * 将 SimPlanCtx(航点/速度/高度) 转换为 JSBSim 可执行的 4 段 XML:
 *   - reset.xml:    初始状态(经纬度/高度/速度/航向)
 *   - script.xml:   运行脚本(含 <input> 调度端口 + <output> UDP遥测 + 航点事件)
 *   - output.xml:   NULL(输出配置内嵌在 script.xml 中)
 *   - aircraft.xml: NULL(使用 JSBSim 内置机型)
 *
 * 与 sim-svr 的分工:
 *   - 本模块负责「生成」XML 字符串
 *   - sim-svr 负责「落地 + 启动」(XML 字符串 → 落盘 → fork+execvp JSBSim)
 */

#include "sim_engine.h"  /* SimPlanCtx, Waypoint */

/* JSBSim XML 内容包(4段XML字符串, 均 malloc'd, NULL=不使用) */
typedef struct {
    char *aircraft;   /* 飞机XML(可空, NULL=用JSBSim内置机型) */
    char *reset;      /* reset.xml: 初始状态 */
    char *output;     /* output.xml(可空, NULL=输出内嵌在script中) */
    char *script;     /* script.xml: 运行脚本(必填) */
} JsbsimXmlBundle;

/* 释放 bundle 内字符串并置 NULL。b 可为 NULL。 */
void jsbsim_xml_bundle_free(JsbsimXmlBundle *b);

/* 将 gentrack 飞行计划转换为 JSBSim 4段XML
 *
 * 参数:
 *   plan           - 飞行计划上下文(航点/速度/高度)
 *   aircraft_name  - JSBSim 机型名(如 "c172p", "737"), 对应 aircraft/ 目录名
 *   tcp_input_port - JSBSim <input> socket 端口(接收 set/get/hold/resume 调度命令)
 *   udp_host       - UDP遥测输出目标地址(如 "127.0.0.1" 或 "192.168.12.254")
 *   udp_port       - UDP遥测输出端口
 *   rate_hz        - 遥测输出频率(Hz, 建议 10)
 *   out            - 输出XML包(caller 用 jsbsim_xml_bundle_free 释放)
 *
 * 返回: 0=成功, -1=失败(航点不足/参数错误)
 *
 * 生成的 script.xml 结构:
 *   <runscript>
 *     <use aircraft="..." initialize="reset"/>
 *     <input type="SOCKET" port="{tcp_input_port}"/>       ← 调度命令入口
 *     <run start="0" end="{duration}" dt="0.008333">
 *       <event name="init"> ... 设置油门/高度/航向 ... </event>
 *       <event name="wp_1"> ... 转向航点1 ... </event>
 *       ...
 *     </run>
 *     <output name="{udp_host}" type="SOCKET" port="{udp_port}" protocol="UDP" rate="{rate_hz}">
 *       <property> position/lat-geod-deg </property>
 *       ... 12个遥测属性 ...
 *     </output>
 *   </runscript>
 */
int jsbsim_xml_build(const SimPlanCtx *plan,
                     const char *aircraft_name,
                     int tcp_input_port,
                     const char *udp_host, int udp_port, int rate_hz,
                     JsbsimXmlBundle *out);

#endif /* GENTRACK_JSBSIM_XML_H */
