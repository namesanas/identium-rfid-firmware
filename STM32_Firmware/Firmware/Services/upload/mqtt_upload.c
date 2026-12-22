#include "mqtt_upload.h"

#include "../Time/time_service.h"
#include "../configuration/reader_settings.h"
#include "../ethernet/http_upload.h"
#include "active_upload_transport.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* CONNECT (login up to 64 + 64) or SUBSCRIBE (two 96-character topics),
 * otherwise short acknowledgements. */
#define MQTT_CONTROL_SIZE          256U
/* Longer than the main loop can block on the RFID module. */
#define MQTT_RESPONSE_TIMEOUT_MS   20000U
#define MQTT_RETRY_MIN_MS          1000U
#define MQTT_RETRY_MAX_MS          60000U
/* A session at least this long resets the reconnect delay. */
#define MQTT_STABLE_SESSION_MS     30000U

#define MQTT_PACKET_CONNECT        0x10U
#define MQTT_PACKET_CONNACK        0x20U
#define MQTT_PACKET_PUBLISH        0x30U
#define MQTT_PACKET_PUBACK         0x40U
#define MQTT_PACKET_SUBSCRIBE      0x82U
#define MQTT_PACKET_SUBACK         0x90U
#define MQTT_PACKET_PINGREQ        0xC0U
#define MQTT_PACKET_PINGRESP       0xD0U

typedef enum
{
    MQTT_RX_TYPE = 0,
    MQTT_RX_LENGTH,
    MQTT_RX_BODY
} MqttUpload_Rx_t;

static Ethernet_RxByteCallback_t g_rxCallback = NULL;

/* Queue, packet and receive buffers are the HTTP uploader's: only one
 * upload mode runs at a time. Valid while g_active != 0. */
static HttpUpload_Workspace_t g_work;
static uint8_t g_active = 0U;

/* Pending events: [length hi][length lo][json] ... */
static uint16_t g_queueHead = 0U;
static uint16_t g_queueTail = 0U;
static uint16_t g_queueUsed = 0U;

static uint8_t g_state = MQTT_UPLOAD_OFFLINE;
static uint32_t g_stateAtMs = 0U;
static uint8_t g_holding = 0U;          /* reconnect delay running */
static uint32_t g_holdUntilMs = 0U;
static uint32_t g_retryDelayMs = 0U;

/* Event being published; kept until it is acknowledged (QoS 1) or sent. */
static uint16_t g_packetLength = 0U;
static uint16_t g_packetSent = 0U;
static uint16_t g_packetId = 0U;        /* last one used */
static uint16_t g_eventId = 0U;         /* of the event in g_work.packet */
static uint8_t g_waitingAck = 0U;
static uint32_t g_ackSinceMs = 0U;

static uint8_t g_control[MQTT_CONTROL_SIZE];
static uint16_t g_controlLength = 0U;
static uint16_t g_controlSent = 0U;

static uint32_t g_lastTxMs = 0U;
static uint32_t g_lastRxMs = 0U;
static uint8_t g_pingPending = 0U;
static uint32_t g_pingAtMs = 0U;

static MqttUpload_Rx_t g_rx = MQTT_RX_TYPE;
static uint8_t g_rxType = 0U;
static uint32_t g_rxRemaining = 0U;
static uint8_t g_rxShift = 0U;
static uint32_t g_rxIndex = 0U;
static uint32_t g_rxHeader = 0U;        /* PUBLISH: bytes before the payload */
static uint16_t g_rxPacketId = 0U;
static uint16_t g_rxStored = 0U;
static uint8_t g_rxTruncated = 0U;

static uint8_t g_connectCode = 0xFFU;
static uint8_t g_refusedTopics = 0U;

/* ------------------------------------------------------------
 * Session
 * ------------------------------------------------------------ */

static void MqttUpload_SetState(uint8_t state)
{
    g_state = state;
    g_stateAtMs = Time_GetTickMs();
}

static void MqttUpload_Hold(uint32_t delayMs)
{
    g_holding = 1U;
    g_holdUntilMs = Time_GetTickMs() + delayMs;
}

/* Forget everything that belongs to the lost connection. The event in
 * g_work.packet stays and is sent again from the start. */
static void MqttUpload_ResetConnection(void)
{
    MqttUpload_SetState(MQTT_UPLOAD_OFFLINE);
    g_packetSent = 0U;
    g_waitingAck = 0U;
    g_controlLength = 0U;
    g_controlSent = 0U;
    g_pingPending = 0U;
    g_rx = MQTT_RX_TYPE;
}

void MqttUpload_OnDisconnected(void)
{
    if(g_state == MQTT_UPLOAD_OFFLINE)
    {
        return;
    }

    if(
        (g_state == MQTT_UPLOAD_READY) &&
        ((Time_GetTickMs() - g_stateAtMs) >= MQTT_STABLE_SESSION_MS)
    )
    {
        g_retryDelayMs = 0U;
    }

    g_retryDelayMs = (g_retryDelayMs == 0U) ? MQTT_RETRY_MIN_MS : (g_retryDelayMs * 2U);
    if(g_retryDelayMs > MQTT_RETRY_MAX_MS)
    {
        g_retryDelayMs = MQTT_RETRY_MAX_MS;
    }

    MqttUpload_ResetConnection();
    MqttUpload_Hold(g_retryDelayMs);
}

static void MqttUpload_Fail(void)
{
    MqttUpload_OnDisconnected();
    (void)ActiveUpload_Transport_Close();
}

/* ------------------------------------------------------------
 * Queue
 * ------------------------------------------------------------ */

static void MqttUpload_QueueWrite(const uint8_t *data, uint16_t length)
{
    uint16_t i;

    for(i = 0U; i < length; i++)
    {
        g_work.queue[g_queueHead] = data[i];
        g_queueHead = (uint16_t)((g_queueHead + 1U) % g_work.queueSize);
    }
    g_queueUsed = (uint16_t)(g_queueUsed + length);
}

static void MqttUpload_QueueRead(uint8_t *data, uint16_t length)
{
    uint16_t i;

    for(i = 0U; i < length; i++)
    {
        data[i] = g_work.queue[g_queueTail];
        g_queueTail = (uint16_t)((g_queueTail + 1U) % g_work.queueSize);
    }
    g_queueUsed = (uint16_t)(g_queueUsed - length);
}

uint16_t MqttUpload_Submit(const uint8_t *json, uint16_t length)
{
    const uint16_t accepted = length;
    /* Fixed header (4), topic with its length (2), packet id (2). */
    const uint32_t overhead = 8U + strlen(ReaderSettings_Get()->mqttPubTopic);
    uint8_t header[2];

    if((json == NULL) || (g_active == 0U) || (g_state != MQTT_UPLOAD_READY))
    {
        return 0U;
    }

    while((length > 0U) && ((json[length - 1U] == '\n') || (json[length - 1U] == '\r')))
    {
        length--;
    }

    if(
        (length == 0U) ||
        ((overhead + length) > g_work.packetSize) ||
        (((uint32_t)g_queueUsed + 2U + length) > g_work.queueSize)
    )
    {
        return 0U;
    }

    header[0] = (uint8_t)(length >> 8U);
    header[1] = (uint8_t)length;
    MqttUpload_QueueWrite(header, 2U);
    MqttUpload_QueueWrite(json, length);
    return accepted;
}

/* ------------------------------------------------------------
 * Packets
 * ------------------------------------------------------------ */

static uint16_t MqttUpload_PutLength(uint8_t *out, uint32_t length)
{
    uint16_t count = 0U;

    do
    {
        uint8_t byte = (uint8_t)(length & 0x7FU);

        length >>= 7U;
        out[count++] = (uint8_t)(byte | ((length != 0U) ? 0x80U : 0U));
    } while(length != 0U);

    return count;
}

static uint16_t MqttUpload_PutString(uint8_t *out, const char *text)
{
    uint16_t length = (uint16_t)strlen(text);

    out[0] = (uint8_t)(length >> 8U);
    out[1] = (uint8_t)length;
    memcpy(&out[2], text, length);
    return (uint16_t)(length + 2U);
}

/* Short packets go through the control buffer, which is emptied between
 * events. Returns 0 when the broker sends faster than it reads. */
static uint8_t MqttUpload_AppendControl(const uint8_t *data, uint16_t length)
{
    if(((uint32_t)g_controlLength + length) > sizeof(g_control))
    {
        return 0U;
    }
    memcpy(&g_control[g_controlLength], data, length);
    g_controlLength = (uint16_t)(g_controlLength + length);
    return 1U;
}

static void MqttUpload_SendConnect(void)
{
    const ReaderSettings_t *settings = ReaderSettings_Get();
    const uint8_t *mac = settings->mac;
    char clientId[24];
    uint8_t flags = 0x02U;  /* clean session: old commands are not replayed */
    uint32_t remaining;
    uint16_t pos = 0U;

    /* Stable and unique per reader. */
    (void)snprintf(clientId, sizeof(clientId), "identium%02X%02X%02X%02X%02X%02X",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    remaining = 10U + 2U + strlen(clientId);
    if(settings->mqttUser[0] != '\0')
    {
        flags |= 0x80U;
        remaining += 2U + strlen(settings->mqttUser);
        if(settings->mqttPassword[0] != '\0')
        {
            flags |= 0x40U;
            remaining += 2U + strlen(settings->mqttPassword);
        }
    }

    g_control[pos++] = MQTT_PACKET_CONNECT;
    pos = (uint16_t)(pos + MqttUpload_PutLength(&g_control[pos], remaining));
    pos = (uint16_t)(pos + MqttUpload_PutString(&g_control[pos], "MQTT"));
    g_control[pos++] = 4U;  /* protocol level 3.1.1 */
    g_control[pos++] = flags;
    g_control[pos++] = (uint8_t)(settings->mqttKeepAlive >> 8U);
    g_control[pos++] = (uint8_t)settings->mqttKeepAlive;
    pos = (uint16_t)(pos + MqttUpload_PutString(&g_control[pos], clientId));
    if((flags & 0x80U) != 0U)
    {
        pos = (uint16_t)(pos + MqttUpload_PutString(&g_control[pos], settings->mqttUser));
    }
    if((flags & 0x40U) != 0U)
    {
        pos = (uint16_t)(pos + MqttUpload_PutString(&g_control[pos], settings->mqttPassword));
    }

    g_controlLength = pos;
    g_controlSent = 0U;
    g_connectCode = 0xFFU;
    g_refusedTopics = 0U;
    g_lastTxMs = Time_GetTickMs();
    g_lastRxMs = g_lastTxMs;
    MqttUpload_SetState(MQTT_UPLOAD_CONNECTING);
}

static uint16_t MqttUpload_NextPacketId(void)
{
    g_packetId++;
    if(g_packetId == 0U)
    {
        g_packetId = 1U;
    }
    return g_packetId;
}

static uint8_t MqttUpload_SendSubscribe(void)
{
    const ReaderSettings_t *settings = ReaderSettings_Get();
    uint8_t packet[MQTT_CONTROL_SIZE];
    uint16_t id;
    uint32_t remaining = 2U;
    uint16_t pos = 0U;

    if(settings->mqttUnicastTopic[0] != '\0')
    {
        remaining += 3U + strlen(settings->mqttUnicastTopic);
    }
    if(settings->mqttBroadcastTopic[0] != '\0')
    {
        remaining += 3U + strlen(settings->mqttBroadcastTopic);
    }
    if(remaining == 2U)
    {
        MqttUpload_SetState(MQTT_UPLOAD_READY);  /* no command topics */
        return 1U;
    }

    id = MqttUpload_NextPacketId();
    packet[pos++] = MQTT_PACKET_SUBSCRIBE;
    pos = (uint16_t)(pos + MqttUpload_PutLength(&packet[pos], remaining));
    packet[pos++] = (uint8_t)(id >> 8U);
    packet[pos++] = (uint8_t)id;
    if(settings->mqttUnicastTopic[0] != '\0')
    {
        pos = (uint16_t)(pos + MqttUpload_PutString(&packet[pos], settings->mqttUnicastTopic));
        packet[pos++] = settings->mqttUnicastQos;
    }
    if(settings->mqttBroadcastTopic[0] != '\0')
    {
        pos = (uint16_t)(pos + MqttUpload_PutString(&packet[pos], settings->mqttBroadcastTopic));
        packet[pos++] = settings->mqttBroadcastQos;
    }

    MqttUpload_SetState(MQTT_UPLOAD_SUBSCRIBING);
    return MqttUpload_AppendControl(packet, pos);
}

/* Build the next PUBLISH from the queue. */
static void MqttUpload_StartNext(void)
{
    const ReaderSettings_t *settings = ReaderSettings_Get();
    uint8_t header[2];
    uint16_t length;
    uint16_t pos = 0U;
    uint32_t remaining;

    if((g_packetLength != 0U) || (g_queueUsed < 2U))
    {
        return;
    }

    MqttUpload_QueueRead(header, 2U);
    length = (uint16_t)(((uint16_t)header[0] << 8U) | header[1]);
    remaining = 2U + strlen(settings->mqttPubTopic) +
                ((settings->mqttPubQos != 0U) ? 2U : 0U) + length;

    g_work.packet[pos++] = (uint8_t)(MQTT_PACKET_PUBLISH | (settings->mqttPubQos << 1U));
    pos = (uint16_t)(pos + MqttUpload_PutLength(&g_work.packet[pos], remaining));
    pos = (uint16_t)(pos + MqttUpload_PutString(&g_work.packet[pos], settings->mqttPubTopic));
    if(settings->mqttPubQos != 0U)
    {
        g_eventId = MqttUpload_NextPacketId();
        g_work.packet[pos++] = (uint8_t)(g_eventId >> 8U);
        g_work.packet[pos++] = (uint8_t)g_eventId;
    }
    MqttUpload_QueueRead(&g_work.packet[pos], length);

    g_packetLength = (uint16_t)(pos + length);
    g_packetSent = 0U;
    g_waitingAck = 0U;
}

/* Returns 1 when everything in the buffer has been sent. */
static uint8_t MqttUpload_SendPart(const uint8_t *data, uint16_t length, uint16_t *sent)
{
    uint16_t remaining = (uint16_t)(length - *sent);
    uint16_t space = ActiveUpload_Transport_GetTxFreeSize();
    uint16_t accepted;

    if(space > remaining)
    {
        space = remaining;
    }
    if(space != 0U)
    {
        accepted = ActiveUpload_Transport_Send(&data[*sent], space);
        if(accepted != 0U)
        {
            *sent = (uint16_t)(*sent + accepted);
            g_lastTxMs = Time_GetTickMs();
        }
    }
    return (*sent >= length) ? 1U : 0U;
}

/* Packets must not interleave: a started event is finished first. */
static void MqttUpload_Pump(void)
{
    uint8_t round;

    for(round = 0U; round < 2U; round++)
    {
        if((g_packetSent == 0U) && (g_controlLength != 0U))
        {
            if(MqttUpload_SendPart(g_control, g_controlLength, &g_controlSent) == 0U)
            {
                return;
            }
            g_controlLength = 0U;
            g_controlSent = 0U;
        }

        if((g_state != MQTT_UPLOAD_READY) || (g_packetLength == 0U) || (g_waitingAck != 0U))
        {
            return;
        }

        if(MqttUpload_SendPart(g_work.packet, g_packetLength, &g_packetSent) == 0U)
        {
            return;
        }

        g_packetSent = 0U;
        if((g_work.packet[0] & 0x06U) != 0U)
        {
            g_waitingAck = 1U;
            g_ackSinceMs = Time_GetTickMs();
        }
        else
        {
            g_packetLength = 0U;
        }
    }
}

/* ------------------------------------------------------------
 * Receive
 * ------------------------------------------------------------ */

static uint8_t MqttUpload_BodyContains(const char *key)
{
    const size_t length = strlen(key);
    size_t i;

    for(i = 0U; (i + length) <= g_rxStored; i++)
    {
        if(memcmp(&g_work.body[i], key, length) == 0)
        {
            return 1U;
        }
    }
    return 0U;
}

static void MqttUpload_Deliver(void)
{
    uint16_t i;

    /* Bit 0 is "retained": a retained reboot would otherwise run again
     * after every reconnect. An event is the reader's own (or another
     * reader's) upload seen through an overlapping topic; answering it
     * would loop. */
    if(
        ((g_rxType & 0x01U) != 0U) || (g_rxTruncated != 0U) || (g_rxCallback == NULL) ||
        (MqttUpload_BodyContains("\"command_type\"") == 0U) ||
        (MqttUpload_BodyContains("\"event_type\"") != 0U)
    )
    {
        return;
    }

    /* The line parser dispatches on LF. */
    for(i = 0U; i < g_rxStored; i++)
    {
        uint8_t byte = g_work.body[i];

        g_rxCallback(((byte == '\r') || (byte == '\n')) ? (uint8_t)' ' : byte);
    }
    g_rxCallback((uint8_t)'\n');
}

/* Returns 0 on a protocol error or a refused login. */
static uint8_t MqttUpload_HandlePacket(void)
{
    const uint8_t *body = g_work.body;
    uint8_t ack[4];
    uint16_t i;

    switch(g_rxType & 0xF0U)
    {
        case MQTT_PACKET_CONNACK:
            if((g_state != MQTT_UPLOAD_CONNECTING) || (g_rxStored < 2U))
            {
                return 0U;
            }
            g_connectCode = body[1];
            return (g_connectCode == 0U) ? MqttUpload_SendSubscribe() : 0U;

        case MQTT_PACKET_SUBACK:
            if(g_state != MQTT_UPLOAD_SUBSCRIBING)
            {
                return 0U;
            }
            for(i = 2U; i < g_rxStored; i++)
            {
                if((body[i] & 0x80U) != 0U)
                {
                    g_refusedTopics++;
                }
            }
            /* Refused topics cost remote commands, not the tag upload. */
            MqttUpload_SetState(MQTT_UPLOAD_READY);
            return 1U;

        case MQTT_PACKET_PUBACK:
            if(
                (g_waitingAck != 0U) && (g_rxStored >= 2U) &&
                ((((uint16_t)body[0] << 8U) | body[1]) == g_eventId)
            )
            {
                g_waitingAck = 0U;
                g_packetLength = 0U;
            }
            return 1U;

        case MQTT_PACKET_PUBLISH:
            if(((g_rxType & 0x04U) != 0U) || (g_rxIndex < 2U) || (g_rxIndex < g_rxHeader))
            {
                return 0U;  /* QoS 2 is never requested; or malformed */
            }
            if((g_rxType & 0x02U) != 0U)
            {
                ack[0] = MQTT_PACKET_PUBACK;
                ack[1] = 2U;
                ack[2] = (uint8_t)(g_rxPacketId >> 8U);
                ack[3] = (uint8_t)g_rxPacketId;
                if(MqttUpload_AppendControl(ack, sizeof(ack)) == 0U)
                {
                    return 0U;
                }
                /* Before the command runs: it may block or restart. */
                MqttUpload_Pump();
            }
            MqttUpload_Deliver();
            return 1U;

        case MQTT_PACKET_PINGRESP:
            g_pingPending = 0U;
            return 1U;

        default:
            return 0U;
    }
}

static void MqttUpload_StoreBodyByte(uint8_t byte)
{
    if((g_rxType & 0xF0U) == MQTT_PACKET_PUBLISH)
    {
        /* Topic (length-prefixed), packet id when QoS > 0, payload. */
        if(g_rxIndex < 2U)
        {
            g_rxHeader = (g_rxHeader << 8U) | byte;
            if(g_rxIndex == 1U)
            {
                g_rxHeader += 2U + (((g_rxType & 0x06U) != 0U) ? 2U : 0U);
            }
            return;
        }
        if(g_rxIndex < g_rxHeader)
        {
            g_rxPacketId = (uint16_t)((g_rxPacketId << 8U) | byte);  /* last two bytes */
            return;
        }
    }

    if(g_rxStored < g_work.bodySize)
    {
        g_work.body[g_rxStored++] = byte;
    }
    else
    {
        g_rxTruncated = 1U;
    }
}

/* Returns 0 when the connection must be closed. */
static uint8_t MqttUpload_ParseByte(uint8_t byte)
{
    switch(g_rx)
    {
        case MQTT_RX_TYPE:
            g_rxType = byte;
            g_rxRemaining = 0U;
            g_rxShift = 0U;
            g_rxIndex = 0U;
            g_rxHeader = 0U;
            g_rxPacketId = 0U;
            g_rxStored = 0U;
            g_rxTruncated = 0U;
            g_rx = MQTT_RX_LENGTH;
            return 1U;

        case MQTT_RX_LENGTH:
            g_rxRemaining |= (uint32_t)(byte & 0x7FU) << g_rxShift;
            if((byte & 0x80U) != 0U)
            {
                g_rxShift = (uint8_t)(g_rxShift + 7U);
                return (g_rxShift <= 21U) ? 1U : 0U;
            }
            g_rx = MQTT_RX_BODY;
            break;

        default:
            MqttUpload_StoreBodyByte(byte);
            g_rxIndex++;
            break;
    }

    if(g_rxIndex < g_rxRemaining)
    {
        return 1U;
    }

    g_rx = MQTT_RX_TYPE;
    return MqttUpload_HandlePacket();
}

/* ------------------------------------------------------------
 * Public functions
 * ------------------------------------------------------------ */

void MqttUpload_Init(Ethernet_RxByteCallback_t rxCallback)
{
    g_rxCallback = rxCallback;
    g_active = 0U;
    MqttUpload_Configure();
}

void MqttUpload_Configure(void)
{
    uint8_t active = (ReaderSettings_GetUploadMode() == READER_SETTINGS_UPLOAD_MQTT) ? 1U : 0U;

    if((active != 0U) && (g_active == 0U))
    {
        /* The buffers held HTTP data until now. */
        HttpUpload_GetWorkspace(&g_work);
        g_queueHead = 0U;
        g_queueTail = 0U;
        g_queueUsed = 0U;
    }
    g_active = active;

    /* An event built for the previous topic is not sent to the new one.
     * The short delay lets the old connection close first. */
    g_packetLength = 0U;
    g_retryDelayMs = 0U;
    MqttUpload_ResetConnection();
    MqttUpload_Hold(MQTT_RETRY_MIN_MS);
}

uint8_t MqttUpload_GetTarget(uint8_t ip[4], uint16_t *port)
{
    const ReaderSettings_t *settings = ReaderSettings_Get();

    if(
        (g_active == 0U) || (ip == NULL) || (port == NULL) ||
        (settings->mqttPort == 0U) || (settings->mqttPubTopic[0] == '\0')
    )
    {
        return 0U;
    }

    if(g_holding != 0U)
    {
        if((int32_t)(Time_GetTickMs() - g_holdUntilMs) < 0)
        {
            return 0U;
        }
        g_holding = 0U;
    }

    memcpy(ip, settings->mqttIp, 4U);
    *port = settings->mqttPort;
    return 1U;
}

void MqttUpload_Task(void)
{
    static uint8_t rx[512];
    uint32_t keepAliveMs = (uint32_t)ReaderSettings_Get()->mqttKeepAlive * 500U;
    uint32_t now;
    uint16_t received;
    uint16_t i;

    if((g_active == 0U) || (g_holding != 0U))
    {
        return;
    }

    if(g_state == MQTT_UPLOAD_OFFLINE)
    {
        MqttUpload_SendConnect();
    }

    received = ActiveUpload_Transport_Receive(rx, sizeof(rx));
    if(received != 0U)
    {
        g_lastRxMs = Time_GetTickMs();
    }
    for(i = 0U; i < received; i++)
    {
        if(MqttUpload_ParseByte(rx[i]) == 0U)
        {
            MqttUpload_Fail();
            return;
        }
        if(g_state == MQTT_UPLOAD_OFFLINE)
        {
            return;  /* a command changed the upload settings */
        }
    }

    if(g_state == MQTT_UPLOAD_READY)
    {
        MqttUpload_StartNext();
    }

    /* Ping at half the keepalive time, also when only sending: a dead
     * broker is then noticed although QoS 0 events get no answer. */
    now = Time_GetTickMs();
    if(
        (g_state == MQTT_UPLOAD_READY) && (g_pingPending == 0U) && (keepAliveMs != 0U) &&
        (((now - g_lastTxMs) >= keepAliveMs) || ((now - g_lastRxMs) >= keepAliveMs))
    )
    {
        static const uint8_t ping[2] = { MQTT_PACKET_PINGREQ, 0U };

        if(MqttUpload_AppendControl(ping, sizeof(ping)) != 0U)
        {
            g_pingPending = 1U;
            g_pingAtMs = now;
        }
    }

    MqttUpload_Pump();

    now = Time_GetTickMs();
    if(
        ((g_state != MQTT_UPLOAD_READY) && ((now - g_stateAtMs) >= MQTT_RESPONSE_TIMEOUT_MS)) ||
        ((g_waitingAck != 0U) && ((now - g_ackSinceMs) >= MQTT_RESPONSE_TIMEOUT_MS)) ||
        ((g_pingPending != 0U) && ((now - g_pingAtMs) >= MQTT_RESPONSE_TIMEOUT_MS))
    )
    {
        MqttUpload_Fail();
    }
}

uint8_t MqttUpload_IsBusy(void)
{
    return ((g_packetLength != 0U) || (g_queueUsed != 0U)) ? 1U : 0U;
}

uint8_t MqttUpload_IsReady(void)
{
    return ((g_active != 0U) && (g_state == MQTT_UPLOAD_READY)) ? 1U : 0U;
}

void MqttUpload_GetStatus(uint8_t *state, uint8_t *connectCode, uint8_t *refusedTopics)
{
    *state = g_state;
    *connectCode = g_connectCode;
    *refusedTopics = g_refusedTopics;
}
