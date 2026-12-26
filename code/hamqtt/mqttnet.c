/*
 * wolfMQTT network callbacks (MqttNet) on top of the Microchip TCP/IP stack.
 * Fully non-blocking: every callback returns immediately, with
 * MQTT_CODE_CONTINUE when the operation is still in progress.
 *
 * The client uses the only TCP_PURPOSE_DEFAULT socket from TCPIPConfig.h.
 */

#include <stdint.h>
#include <string.h>
#include "mqttnet.h"
#include "../net/TCPIP.h"
#include "../time/time.h"

typedef struct {
    TCP_SOCKET socket;
    uint8_t connecting;     /* 1 while DNS, ARP or the TCP handshake is in progress */
    uint32_t start_ms;      /* time when connecting started */
} mqttnet_ctx_t;

static mqttnet_ctx_t ctx = {INVALID_SOCKET, 0, 0};

static int net_disconnect(void *context) {
    mqttnet_ctx_t *c = (mqttnet_ctx_t*)context;

    if (c->socket != INVALID_SOCKET) {
        /* The first call sends FIN, the second one RST, which frees the socket
         * at once. There is only one socket for MQTT, so it must not linger
         * waiting for a broker that may be gone. */
        BOOL established = TCPIsConnected(c->socket);
        TCPDisconnect(c->socket);
        if (established) {
            TCPDisconnect(c->socket);
        }
        c->socket = INVALID_SOCKET;
    }
    c->connecting = 0;
    return MQTT_CODE_SUCCESS;
}

static int net_connect(void *context, const char *host, word16 port, int timeout_ms) {
    mqttnet_ctx_t *c = (mqttnet_ctx_t*)context;

    if (!c->connecting) {
        net_disconnect(c);
        c->connecting = 1;
        c->start_ms = millis();
    }

    if (c->socket == INVALID_SOCKET) {
        /* The stack resolves the host name (or a dotted IP address) by itself.
         * The previous connection may still be closing, so keep trying. */
        c->socket = TCPOpen((DWORD)(PTR_BASE)host, TCP_OPEN_RAM_HOST, port, TCP_PURPOSE_DEFAULT);
    }
    else if (TCPIsConnected(c->socket)) {
        c->connecting = 0;
        return MQTT_CODE_SUCCESS;
    }

    if ((uint32_t)(millis() - c->start_ms) > (uint32_t)timeout_ms) {
        net_disconnect(c);
        return MQTT_CODE_ERROR_TIMEOUT;
    }
    return MQTT_CODE_CONTINUE;
}

static int net_read(void *context, byte *buf, int buf_len, int timeout_ms) {
    mqttnet_ctx_t *c = (mqttnet_ctx_t*)context;
    WORD len;

    (void)timeout_ms;   /* handled by the state machine in hamqtt.c */

    /* Data received before the broker closed the connection is still readable */
    len = TCPIsGetReady(c->socket);
    if (len == 0) {
        return TCPIsConnected(c->socket) ? MQTT_CODE_CONTINUE : MQTT_CODE_ERROR_NETWORK;
    }
    if (buf_len < (int)len) {
        len = (WORD)buf_len;
    }
    return TCPGetArray(c->socket, buf, len);
}

static int net_write(void *context, const byte *buf, int buf_len, int timeout_ms) {
    mqttnet_ctx_t *c = (mqttnet_ctx_t*)context;
    WORD len;

    (void)timeout_ms;

    if (!TCPIsConnected(c->socket)) {
        return MQTT_CODE_ERROR_NETWORK;
    }
    /* Write what fits, wolfMQTT calls again for the rest */
    len = TCPIsPutReady(c->socket);
    if (len == 0) {
        return MQTT_CODE_CONTINUE;
    }
    if (buf_len < (int)len) {
        len = (WORD)buf_len;
    }
    len = TCPPutArray(c->socket, (BYTE*)buf, len);
    TCPFlush(c->socket);
    return len;
}

void mqttnet_init(MqttNet *net) {
    memset(net, 0x00, sizeof(MqttNet));
    net->context = &ctx;
    net->connect = net_connect;
    net->read = net_read;
    net->write = net_write;
    net->disconnect = net_disconnect;
}
