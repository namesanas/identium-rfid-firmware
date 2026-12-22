#ifndef RFID_CONTROLLER_MQTT_UPLOAD_H_
#define RFID_CONTROLLER_MQTT_UPLOAD_H_

#include <stdint.h>

#include "../ethernet/ethernet_service.h"

/*
 * MQTT upload transport (protocol specification Part E).
 *
 * A MQTT 3.1.1 client on the active upload connection (Ethernet or WiFi).
 * Every JSON event is one PUBLISH to upload.mqtt.pub_topic; commands
 * arrive on the unicast and broadcast topics and are fed to the Identium
 * command parser exactly like a JSON line received over TCP.
 *
 * The broker is an IPv4 address without TLS. QoS 0 and 1 are supported;
 * a configured QoS 2 is stored as 1.
 */

#define MQTT_UPLOAD_OFFLINE       0U
#define MQTT_UPLOAD_CONNECTING    1U  /* CONNECT sent */
#define MQTT_UPLOAD_SUBSCRIBING   2U  /* SUBSCRIBE sent */
#define MQTT_UPLOAD_READY         3U

void MqttUpload_Init(Ethernet_RxByteCallback_t rxCallback);

/* Re-read the reader settings and start a new session. */
void MqttUpload_Configure(void);

/* Broker address. Returns 0 when MQTT is not configured, and while a
 * reconnect is being delayed: the caller then closes the connection. */
uint8_t MqttUpload_GetTarget(uint8_t ip[4], uint16_t *port);

/* The TCP connection is established: send / receive. */
void MqttUpload_Task(void);

/* The TCP connection was lost. An unacknowledged event is sent again in
 * the next session. */
void MqttUpload_OnDisconnected(void);

/* Queue one JSON event (a trailing newline is removed). Returns length
 * when queued, 0 when the session is not ready or the queue is full. */
uint16_t MqttUpload_Submit(const uint8_t *json, uint16_t length);

/* 1 while an event is in flight or waiting. */
uint8_t MqttUpload_IsBusy(void);

/* 1 when the broker accepted the login and the subscriptions were answered. */
uint8_t MqttUpload_IsReady(void);

/* For diagnostics: MQTT_UPLOAD_*, the last CONNACK code (4 or 5 = login
 * refused, 255 = no answer yet) and the number of refused subscriptions. */
void MqttUpload_GetStatus(uint8_t *state, uint8_t *connectCode, uint8_t *refusedTopics);

#endif /* RFID_CONTROLLER_MQTT_UPLOAD_H_ */
