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
#define MQTT_KEEP_ALIVE_S       60      /* broker reports us offline after 1.5 of this time */
#define MQTT_NET_TIMEOUT_MS     10000   /* DNS + ARP + TCP handshake */
#define MQTT_CMD_TIMEOUT_MS     5000    /* one connect, publish or ping */
#define MQTT_RECONNECT_MS       5000    /* delay after a failure */
#define MQTT_VALUE_INTERVAL_S   60      /* all measurements are sent once a minute */
#define MQTT_EXPIRE_AFTER_S     200     /* HA marks a sensor unavailable after three missing values */
#define MQTT_WARMUP_S           60      /* time needed to gather radiation samples */
#define MQTT_DISCOVERY_DELAY_MS 5000    /* HA needs time to subscribe before values are sent */

#define HA_STATUS_TOPIC         "homeassistant/status"
#define HA_FIRMWARE_VERSION     __DATE__        /* there is no version number, so build date is reported */

/* Order has to match the table below */
enum {SENSOR_RADIATION, SENSOR_CPM, SENSOR_TEMPERATURE, SENSOR_HUMIDITY, SENSOR_PRESSURE, SENSOR_COUNT};
#define ALL_SENSORS ((1 << SENSOR_COUNT) - 1)

typedef struct {
    const char* name;
    const char* state_topic;
    const char* unit_of_measurement;
    const char* device_class;           /* NULL if HA has no proper class */
    const char* unique_id;
    uint8_t precision;                  /* decimal places shown by HA */
} ha_sensor_t;

static const ha_sensor_t sensors[SENSOR_COUNT] = {
    {"Promieniowanie",          "radiation",   "\xCE\xBC" "Sv/h", NULL,                   "rad",   3},
    {"Impulsy na minute",       "cpm",         "CPM",             NULL,                   "cpm",   0},
    {"Temperatura",             "temperature", "\xC2\xB0" "C",    "temperature",          "temp",  1},
    {"Wilgotnosc powietrza",    "humidity",    "%",               "humidity",             "hum",   1},
    {"Cisnienie atmosferyczne", "pressure",    "hPa",             "atmospheric_pressure", "press", 1}
};

typedef enum {MQTT_STATE_WAIT, MQTT_STATE_NET_CONNECT, MQTT_STATE_CONNECT, MQTT_STATE_SUBSCRIBE, MQTT_STATE_READY, MQTT_STATE_PUBLISH, MQTT_STATE_PING} mqtt_state_t;

static char MQTTTopicBuffer[128];
static char MQTTMessageBuffer[768];
static byte mqttTxBuffer[512];      /* larger messages are sent in chunks */
static byte mqttRxBuffer[256];      /* larger payloads are received in chunks */

static MqttClient mqttClient;
static MqttNet mqttNet;

/* wolfMQTT keeps progress of a non-blocking command in its object, so the
 * object has to persist between calls. It is cleared when a state is entered. */
static union {
    MqttConnect connect;
    MqttSubscribe subscribe;
    MqttPublish publish;
    MqttPing ping;
} mqttOp;

static mqtt_state_t mqttState = MQTT_STATE_WAIT;
static uint32_t mqttStateTimer = 0;     /* time of entering current state */
static uint32_t mqttLastTx = 0;         /* time of last transmission, for keep-alive */
static uint16_t mqttPacketId = 0;
static MqttMessage mqttWill;
static MqttTopic mqttSubscription;

/* Messages waiting to be sent, one bit for each sensor. A bit is cleared when
 * the broker acknowledges the message. */
static uint8_t pendingDiscovery = 0;
static uint8_t pendingValues = 0;
static uint8_t pendingOnline = 0;
static enum {SENDING_DISCOVERY, SENDING_ONLINE, SENDING_VALUE} sendingType;
static uint8_t sendingMask = 0;

static uint32_t valuesTimer = 0;        /* values are sent when valuesDelay passes since this time */
static uint32_t valuesDelay = 0;
static uint8_t haStarted = 0;           /* HA has announced its start */
static uint32_t haStartedTimer = 0;
static uint32_t haStartedDelay = 0;

static char mqttBaseTopic[72];          /* configured topic and device ID */
static char mqttStatusTopic[80];
static char mqttClientId[24];           /* MQTT 3.1.1 guarantees support for up to 23 characters */

static void mqtt_enter_state(mqtt_state_t state) {
    memset(&mqttOp, 0x00, sizeof(mqttOp));
    mqttState = state;
    mqttStateTimer = millis();
}

/* Incoming message. The only subscribed topic is HA status, which is "online"
 * when HA starts. Discovery is then repeated after a random delay, so HA is not
 * flooded by all its devices at once. */
static int mqtt_on_receive(MqttClient *client, MqttMessage *msg, byte msg_new, byte msg_done) {
    (void)client;
    if (msg_new && msg_done
            && msg->topic_name_len == strlen(HA_STATUS_TOPIC) && !memcmp(msg->topic_name, HA_STATUS_TOPIC, msg->topic_name_len)
            && msg->buffer_len == 6 && !memcmp(msg->buffer, "online", 6)) {
        printf("Home Assistant is online\r\n");
        haStarted = 1;
        haStartedTimer = millis();
        haStartedDelay = 1000 + (egeigerId ^ millis()) % 4000;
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
    snprintf(mqttBaseTopic, sizeof(mqttBaseTopic), "%s/eg%04X", config.mqtt_topic, egeigerId);
    snprintf(mqttStatusTopic, sizeof(mqttStatusTopic), "%s/status", mqttBaseTopic);
    mqtt_reset_client();
    mqtt_enter_state(MQTT_STATE_WAIT);
}

uint8_t mqtt_is_connected(void) {
    return (mqttState == MQTT_STATE_SUBSCRIBE) || (mqttState == MQTT_STATE_READY) || (mqttState == MQTT_STATE_PUBLISH) || (mqttState == MQTT_STATE_PING);
}

static uint16_t mqtt_next_packet_id(void) {
    if (++mqttPacketId == 0) mqttPacketId = 1;
    return mqttPacketId;
}

static void mqtt_prepare_connect(void) {
    /* Broker publishes this message when the connection is lost */
    memset(&mqttWill, 0x00, sizeof(mqttWill));
    mqttWill.topic_name = mqttStatusTopic;
    mqttWill.buffer = (byte*)"offline";
    mqttWill.total_len = strlen("offline");
    mqttWill.qos = MQTT_QOS_1;
    mqttWill.retain = 1;
    mqttOp.connect.enable_lwt = 1;
    mqttOp.connect.lwt_msg = &mqttWill;
    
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

static void mqtt_prepare_subscribe(void) {
    memset(&mqttSubscription, 0x00, sizeof(mqttSubscription));
    mqttSubscription.topic_filter = HA_STATUS_TOPIC;
    mqttSubscription.qos = MQTT_QOS_1;
    mqttOp.subscribe.packet_id = mqtt_next_packet_id();
    mqttOp.subscribe.topic_count = 1;
    mqttOp.subscribe.topics = &mqttSubscription;
}

/* Discovery, availability and all values are sent again, so HA gets a complete
 * set even if it or the broker has lost previous messages. */
static void mqtt_announce(void) {
    haStarted = 0;
    pendingDiscovery = ALL_SENSORS;
    pendingOnline = 1;
    pendingValues = 0;
}

/* "~" is replaced with the base topic by HA */
static void mqtt_prepare_discovery(uint8_t sensor) {
    const ha_sensor_t* s = &sensors[sensor];
    char class[48];
    
    class[0] = '\0';
    if (s->device_class != NULL) {
        snprintf(class, sizeof(class), "\"dev_cla\":\"%s\",", s->device_class);
    }
    snprintf(MQTTTopicBuffer, sizeof(MQTTTopicBuffer), "homeassistant/sensor/eg%04X%s/config", egeigerId, s->unique_id);
    snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer),
            "{\"~\":\"%s\",\"name\":\"%s\",\"uniq_id\":\"eg%04X%s\",\"stat_t\":\"~/%s\",\"avty_t\":\"~/status\","
            "\"unit_of_meas\":\"%s\",%s\"stat_cla\":\"measurement\",\"sug_dsp_prc\":%u,\"exp_aft\":%u,"
            "\"dev\":{\"ids\":[\"EG%04X\"],\"name\":\"EtherGeiger\",\"mf\":\"DIY\",\"mdl\":\"EtherGeiger\",\"sw\":\"" HA_FIRMWARE_VERSION "\"},"
            "\"o\":{\"name\":\"EtherGeiger\",\"sw\":\"" HA_FIRMWARE_VERSION "\"}}",
            mqttBaseTopic, s->name, egeigerId, s->unique_id, s->state_topic,
            s->unit_of_measurement, class, (unsigned)s->precision, (unsigned)MQTT_EXPIRE_AFTER_S, egeigerId);
}

static void mqtt_prepare_value(uint8_t sensor) {
    snprintf(MQTTTopicBuffer, sizeof(MQTTTopicBuffer), "%s/%s", mqttBaseTopic, sensors[sensor].state_topic);
    switch (sensor) {
        case SENSOR_RADIATION:
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "%.4f", cpm2sievert(cpm()));
        break;
        
        case SENSOR_CPM:
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "%u", (unsigned)cpm());
        break;
        
        case SENSOR_TEMPERATURE:
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "%.2f", bme_temperature);
        break;
        
        case SENSOR_HUMIDITY:
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "%.2f", bme_humidity);
        break;
        
        case SENSOR_PRESSURE:
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "%.2f", bme_pressure);
        break;
    }
}

static uint8_t lowest_bit(uint8_t mask) {
    uint8_t i = 0;
    while (!(mask & (1 << i))) i++;
    return i;
}

/* Starts publishing of the next message, if there is one to be sent */
static uint8_t mqtt_start_publish(void) {
    uint8_t sensor;
    
    if ( haStarted && ((uint32_t)(millis() - haStartedTimer) > haStartedDelay) ) {
        mqtt_announce();
    }
    if ( !pendingDiscovery && !pendingOnline && (uptime() > MQTT_WARMUP_S) && ((uint32_t)(millis() - valuesTimer) >= valuesDelay) ) {
        valuesTimer = millis();
        valuesDelay = MQTT_VALUE_INTERVAL_S * 1000UL;
        pendingValues = ALL_SENSORS;
    }
    if (!bme_valid) {
        /* Nothing is better than false values, HA will mark these sensors as unavailable */
        pendingValues &= (1 << SENSOR_RADIATION) | (1 << SENSOR_CPM);
    }
    
    if (pendingDiscovery) {
        sensor = lowest_bit(pendingDiscovery);
        sendingType = SENDING_DISCOVERY;
        mqtt_prepare_discovery(sensor);
    }
    else if (pendingOnline) {
        sensor = 0;
        sendingType = SENDING_ONLINE;
        snprintf(MQTTTopicBuffer, sizeof(MQTTTopicBuffer), "%s", mqttStatusTopic);
        snprintf(MQTTMessageBuffer, sizeof(MQTTMessageBuffer), "online");
    }
    else if (pendingValues) {
        sensor = lowest_bit(pendingValues);
        sendingType = SENDING_VALUE;
        mqtt_prepare_value(sensor);
    }
    else {
        return 0;
    }
    sendingMask = 1 << sensor;
    
    mqtt_enter_state(MQTT_STATE_PUBLISH);
    mqttOp.publish.topic_name = MQTTTopicBuffer;
    mqttOp.publish.buffer = (byte*)MQTTMessageBuffer;
    mqttOp.publish.total_len = strlen(MQTTMessageBuffer);
    mqttOp.publish.qos = MQTT_QOS_1;
    /* Values are not retained, otherwise HA could take an old value for a new one */
    mqttOp.publish.retain = (sendingType != SENDING_VALUE);
    mqttOp.publish.packet_id = mqtt_next_packet_id();
    printf("MQTT sending to %s: %s\r\n", MQTTTopicBuffer, MQTTMessageBuffer);
    return 1;
}

/* Called when the broker has acknowledged current message */
static void mqtt_published(void) {
    switch (sendingType) {
        case SENDING_DISCOVERY:
        pendingDiscovery &= ~sendingMask;
        break;
        
        case SENDING_ONLINE:
        pendingOnline = 0;
        valuesTimer = millis();
        valuesDelay = MQTT_DISCOVERY_DELAY_MS;
        break;
        
        case SENDING_VALUE:
        pendingValues &= ~sendingMask;
        mqtt_last_publish = uptime();
        break;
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
            mqtt_announce();
            mqtt_enter_state(MQTT_STATE_SUBSCRIBE);
            mqtt_prepare_subscribe();
        }
        break;
        
        case MQTT_STATE_SUBSCRIBE:
        rc = MqttClient_Subscribe(&mqttClient, &mqttOp.subscribe);
        if (rc == MQTT_CODE_ERROR_SUBSCRIBE_REJECTED) {
            /* Not essential, only HA restarts will not be noticed */
            printf("MQTT broker rejected subscription\r\n");
            rc = MQTT_CODE_SUCCESS;
        }
        if (mqtt_command_done("subscribe", rc)) {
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
