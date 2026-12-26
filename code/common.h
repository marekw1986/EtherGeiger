/* 
 * File:   common.h
 * Author: Marek
 *
 * Created on 20 grudnia 2015, 22:10
 */

#ifndef COMMON_H
#define	COMMON_H

#include <stdint.h>
#include "net/TCPIP.h"
#include "fatfs/ff.h"

typedef struct {
	uint16_t year;	/* 2000..2099 */
	uint8_t month;	/* 1..12 */
	uint8_t	mday;	/* 1.. 31 */
	uint8_t	wday;	/* 1..7 */
	uint8_t	hour;	/* 0..23 */
	uint8_t	min;	/* 0..59 */
	uint8_t	sec;	/* 0..59 */
} RTC;

double bme_temperature;
double bme_pressure;
double bme_humidity;
uint32_t bme_timestamp;
uint8_t bme_valid;      /* 1 when the last BME280 reading was successful */

int16_t dht_temperature;
uint16_t dht_humidity;
uint32_t dht_timestamp;

uint32_t mqtt_last_publish;
uint16_t egeigerId;

#ifdef	__cplusplus
extern "C" {
#endif

FRESULT FormatSpiFlashDisk (void);
unsigned char BcdToByte(unsigned char bcd);
unsigned char ByteToBcd(unsigned char i);
unsigned char StringToMACAddress(BYTE* str, MAC_ADDR* MACAddress);
char* constructJSON (char* buf, uint16_t len);
uint8_t contain_space(const char* str);
uint32_t compute_id_from_mac(void);

#ifdef	__cplusplus
}
#endif

#endif	/* COMMON_H */

