#ifndef _MQTTNET_H_
#define _MQTTNET_H_

#include "wolfmqtt/mqtt_client.h"

#ifdef	__cplusplus
extern "C" {
#endif

/* Fills the wolfMQTT network structure with callbacks for the Microchip TCP/IP stack */
void mqttnet_init(MqttNet *net);

#ifdef	__cplusplus
}
#endif

#endif // _MQTTNET_H_
