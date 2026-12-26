#ifndef _HAMQTT_H_
#define _HAMQTT_H_

#include <stdint.h>

#ifdef	__cplusplus
extern "C" {
#endif

void mqtt_init(void);
void handle_hamqtt(void);
uint8_t mqtt_is_connected(void);
    
#ifdef	__cplusplus
}
#endif

#endif // _HAMQTT_H_
