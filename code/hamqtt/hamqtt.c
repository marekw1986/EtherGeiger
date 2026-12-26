#include <stdio.h>
#include <string.h>
#include "hamqtt.h"
#include "mqttnet.h"
#include "../geiger/geiger.h"
#include "../config/config.h"
#include "../time/time.h"
#include "../common.h"
#include "wolfmqtt/mqtt_client.h"

#define MQTT_DEFAULT_PORT       1883
#define MQTT_KEEP_ALIVE_S       120
#define MQTT_NET_TIMEOUT_MS     10000   /* DNS + ARP + TCP handshake */
#define MQTT_CMD_TIMEOUT_MS     5000    /* one connect, publish or ping */
#define MQTT_RECONNECT_MS       5000    /* delay after a failure */
#define MQTT_VALUE_INTERVAL_S   30      /* one value is sent every 30 seconds */
#define MQTT_WARMUP_S           60      /* time needed to gather radiation samples */

#define DISCOVERY_MSG_NUMBER 4

typedef struct {
    const char* name;
    const char* state_topic;
    const char* unit_of_measurement;
    const char* device_class;
    const char* value_template;
    const char* unique_id;
} disco_message_t;

const disco_message_t discoveryMessagesConst[DISCOVERY_MSG_NUMBER] = {
    {
        "Promieniowanie",
        "radiation",
        "uSiv/h",
        NULL,
        "{{ value | float }}",
        "rad"
    },
    {
        "Temperatura",
        "temperature",
        "\u00B0C", //"\\xC2\\xB0C",
        "temperature",
        "{{ value | float }}",
        "temp"
    },
    {
        "Wilgotnosc powietrza",
        "humidity",
        "%",
        "humidity",
        "{{ value | float }}",
        "hum"
    },
    {
        "Cisnienie atmosferyczne",
        "pressure",
        "hPa",
        "pressure",
        "{{ value | float }}",
        "press"
    }
};

typedef enum {MQTT_STATE_WAIT, MQTT_STATE_NET_CONNECT, MQTT_STATE_CONNECT, MQTT_STATE_READY, MQTT_STATE_PUBLISH, MQTT_STATE_PING} mqtt_state_t;

enum {MQTT_RADIATION, MQTT_TEMPERATURE, MQTT_HUMIDITY, MQTT_PRESSURE};

static char MQTTTopicBuffer[128];
static char MQTTMessageBuffer[512];
static byte mqttTxBuffer[512];      /* larger messages are sent in chunks */
static byte mqttRxBuffer[256];      /* larger payloads are received in chunks */

static MqttClient mqttClient;
static MqttNet mqttNet;

/* wolfMQTT keeps progress of a non-blocking command in its object, so the
 * object has to persist between calls. It is cleared when a state is entered. */
static union {
    MqttConnect connect;
    MqttPublish publish;
    MqttPing ping;
} mqttOp;

static mqtt_state_t mqttState = MQTT_STATE_WAIT;
static uint32_t mqttStateTimer = 0;     /* time of entering current state */
static uint32_t mqttLastTx = 0;         /* time of last transmission, for keep-alive */
static uint32_t mqttValueTimer = 0;     /* uptime of last published value */
static uint16_t mqttPacketId = 0;
static uint8_t mqttMessageNumber = 0;
static uint8_t discoveryMessagesSent = 0;
static char mqttClientId[24];           /* MQTT 3.1.1 guarantees support for up to 23 characters */

static void mqtt_enter_state(mqtt_state_t state) {
    memset(&mqttOp, 0x00, sizeof(mqttOp));
    mqttState = state;
    mqttStateTimer = millis();
}

/* Incoming message. Payloads larger than mqttRxBuffer arrive in several calls:
 * msg_new marks the first part, msg_done the last one.
 * Nothing is subscribed at the moment. */
static int mqtt_on_receive(MqttClient *client, MqttMessage *msg, byte msg_new, byte msg_done) {
    (void)client;
    if (msg_new) {
        printf("MQTT received from %.*s: ", (int)msg->topic_name_len, msg->topic_name);
    }
    printf("%.*s", (int)msg->buffer_len, (const char*)msg->buffer);
    if (msg_done) {
        printf("\r\n");
    }
    return MQTT_CODE_SUCCESS;
}

static void mqtt_reset_client(void) {
    mqttnet_init(&mqttNet);
    MqttClient_Init(&mqttClient, &mqttNet, mqtt_on_receive, mqttTxBuffer, sizeof(mqttTxBuffer), mqttRxBuffer, sizeof(mqttRxBuffer), MQTT_CMD_TIMEOUT_MS);
}

/* Drops the connection. Next attempt is made after MQTT_RECONNECT_MS.
 * A message which has not been acknowledged is sent again. */
static void mqtt_fail(const char *what, int rc) {
    printf("MQTT %s failed: %d\r\n", what, rc);
    MqttClient_NetDisconnect(&mqttClient);
    mqtt_reset_client();
    mqtt_enter_state(MQTT_STATE_WAIT);
}

/* Returns 1 when the command is finished, 0 when it is in progress or has failed */
static uint8_t mqtt_command_done(const char *what, int rc) {
    if (rc == MQTT_CODE_CONTINUE || rc == MQTT_CODE_PUB_CONTINUE) {
        if ((uint32_t)(millis() - mqttStateTimer) > MQTT_CMD_TIMEOUT_MS) {
            mqtt_fail(what, MQTT_CODE_ERROR_TIMEOUT);
        }
        return 0;
    }
    if (rc != MQTT_CODE_SUCCESS) {
        mqtt_fail(what, rc);
        return 0;
    }
    mqttLastTx = millis();
    return 1;
}

void mqtt_init(void) {
    snprintf(mqttClientId, sizeof(mqttClientId), "EtherGeiger-%04X", egeigerId);
    mqtt_reset_client();
    mqtt_enter_state(MQTT_STATE_WAIT);
}

uint8_t mqtt_is_connected(void) {
    return (mqttState == MQTT_STATE_READY) || (mqttState == MQTT_STATE_PUBLISH) || (mqttState == MQTT_STATE_PING);
}

static void mqtt_prepare_connect(void) {
    mqttOp.connect.client_id = mqttClientId;
    mqttOp.connect.keep_alive_sec = MQTT_KEEP_ALIVE_S;
    mqttOp.connect.clean_session = 1;
    if (config.mqtt_username[0]) {
        mqttOp.connect.username = config.mqtt_username;
        if (config.mqtt_password[0]) {
            mqttOp.connect.password = config.mqtt_password;
        }
    }
}

static void mqtt_prepare_discovery(void) {
    const disco_message_t* disco = &discoveryMessagesConst[mqttMessageNumber];
    char class[64];
    
    class[0] = '\0';
    if (disco->device_class != NULL) {
        snprintf(class, sizeof(class), "\"device_class\":\"%s\",", disco->device_class);
    }
    snprintf(MQTTTopicBuffer, sizeof(MQTTTopicBuffer), "homeassistant/sensor/eg%04X%s/config", egeigerId, disco->unique_id);
    snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "{\"name\":\"%s\",\"stat_t\":\"%s/%s\",\"unit_of_meas\":\"%s\",%s\"uniq_id\":\"eg%04X%s\",\"dev\":{\"ids\":[\"EG%04X\"],\"name\":\"EtherGeiger\"}}", disco->name, config.mqtt_topic, disco->state_topic, disco->unit_of_measurement, class, egeigerId, disco->unique_id, egeigerId);
}

static void mqtt_prepare_value(void) {
    snprintf(MQTTTopicBuffer, sizeof(MQTTTopicBuffer), "%s/%s", config.mqtt_topic, discoveryMessagesConst[mqttMessageNumber].state_topic);
    switch (mqttMessageNumber) {
        case MQTT_RADIATION:
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "%.4f", cpm2sievert(cpm()));
        break;
        
        case MQTT_TEMPERATURE:
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "%.2f", bme_temperature);
        break;
        
        case MQTT_HUMIDITY:
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "%.2f", bme_humidity);
        break;
        
        case MQTT_PRESSURE:
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "%.2f", bme_pressure);
        break;
    }
}

/* Starts publishing of the next message, if there is one to be sent */
static uint8_t mqtt_start_publish(void) {
    if (!discoveryMessagesSent) {
        mqtt_prepare_discovery();
    }
    else if ( (uptime() > MQTT_WARMUP_S) && ((uint32_t)(uptime() - mqttValueTimer) >= MQTT_VALUE_INTERVAL_S) ) {
        mqtt_prepare_value();
    }
    else {
        return 0;
    }
    
    if (++mqttPacketId == 0) mqttPacketId = 1;
    mqtt_enter_state(MQTT_STATE_PUBLISH);
    mqttOp.publish.topic_name = MQTTTopicBuffer;
    mqttOp.publish.buffer = (byte*)MQTTMessageBuffer;
    mqttOp.publish.total_len = strlen(MQTTMessageBuffer);
    mqttOp.publish.qos = MQTT_QOS_1;
    mqttOp.publish.retain = !discoveryMessagesSent;
    mqttOp.publish.packet_id = mqttPacketId;
    printf("MQTT sending to %s: %s\r\n", MQTTTopicBuffer, MQTTMessageBuffer);
    return 1;
}

/* Called when the broker has acknowledged current message */
static void mqtt_published(void) {
    if (discoveryMessagesSent) {
        mqttValueTimer = uptime();
        mqtt_last_publish = uptime();
    }
    if (++mqttMessageNumber >= DISCOVERY_MSG_NUMBER) {
        mqttMessageNumber = 0;
        discoveryMessagesSent = 1;
    }
}

void handle_hamqtt(void) {
    int rc;
    
    switch (mqttState) {
        case MQTT_STATE_WAIT:
        if ( config.mqtt_server[0] && ((uint32_t)(millis() - mqttStateTimer) > MQTT_RECONNECT_MS) ) {
            mqtt_enter_state(MQTT_STATE_NET_CONNECT);
        }
        break;
        
        case MQTT_STATE_NET_CONNECT:
        rc = MqttClient_NetConnect(&mqttClient, config.mqtt_server, config.mqtt_port ? config.mqtt_port : MQTT_DEFAULT_PORT, MQTT_NET_TIMEOUT_MS, 0, NULL);
        if (rc == MQTT_CODE_CONTINUE) break;    /* timeout is handled in mqttnet.c */
        if (rc != MQTT_CODE_SUCCESS) {
            mqtt_fail("TCP connection", rc);
            break;
        }
        mqtt_enter_state(MQTT_STATE_CONNECT);
        mqtt_prepare_connect();
        break;
        
        case MQTT_STATE_CONNECT:
        rc = MqttClient_Connect(&mqttClient, &mqttOp.connect);
        if (rc == MQTT_CODE_ERROR_CONNECT_REFUSED) {
            printf("MQTT broker refused connection, code: %d\r\n", mqttOp.connect.ack.return_code);
        }
        if (mqtt_command_done("login", rc)) {
            printf("MQTT connected\r\n");
            mqtt_enter_state(MQTT_STATE_READY);
        }
        break;
        
        case MQTT_STATE_READY:
        rc = MqttClient_WaitMessage(&mqttClient, 0);
        if (rc != MQTT_CODE_SUCCESS && rc != MQTT_CODE_CONTINUE) {
            mqtt_fail("connection", rc);
            break;
        }
        /* New command must not be started in the middle of a received packet */
        if (MqttClient_IsMessageActive(&mqttClient, NULL)) break;
        if (mqtt_start_publish()) break;
        if ((uint32_t)(millis() - mqttLastTx) > (MQTT_KEEP_ALIVE_S * 1000UL / 2)) {
            mqtt_enter_state(MQTT_STATE_PING);
        }
        break;
        
        case MQTT_STATE_PUBLISH:
        rc = MqttClient_Publish(&mqttClient, &mqttOp.publish);
        if (mqtt_command_done("publish", rc)) {
            mqtt_published();
            mqtt_enter_state(MQTT_STATE_READY);
        }
        break;
        
        case MQTT_STATE_PING:
        rc = MqttClient_Ping_ex(&mqttClient, &mqttOp.ping);
        if (mqtt_command_done("ping", rc)) {
            mqtt_enter_state(MQTT_STATE_READY);
        }
        break;
    }
}
