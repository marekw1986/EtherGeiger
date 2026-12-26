/* wolfMQTT build options for EtherGeiger (PIC32MX270 + Microchip TCP/IP stack).
 *
 * This is the only project-specific file in the wolfMQTT directory; everything
 * else is an unmodified subset of the upstream 2.2.0 release, so the library
 * can be upgraded by overwriting the other files. */

#ifndef WOLFMQTT_OPTIONS_H
#define WOLFMQTT_OPTIONS_H

/* Network callbacks never block, commands return MQTT_CODE_CONTINUE */
#define WOLFMQTT_NONBLOCK

/* Timeouts and keep-alive are handled by the state machine in hamqtt.c */
#define WOLFMQTT_NO_TIME

/* Only QoS 0 and 1 are used, and every session is a clean session */
#define WOLFMQTT_MAX_QOS 1
#define WOLFMQTT_NO_SESSION_REPLAY

/* One command at a time is in flight */
#define MQTT_MAX_SEND_INFLIGHT 2

/* Save flash */
#define WOLFMQTT_NO_STDIO
#define WOLFMQTT_NO_ERROR_STRINGS

/* Not enabled: ENABLE_MQTT_TLS, WOLFMQTT_V5, WOLFMQTT_SN, WOLFMQTT_MULTITHREAD */

#endif /* WOLFMQTT_OPTIONS_H */
