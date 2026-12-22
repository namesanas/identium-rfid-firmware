#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../Firmware/Services/upload/mqtt_upload.c"

/* Scripted broker: the test reads what the reader sent and queues the
 * answer. The socket takes at most 700 bytes per call, so long events go
 * out in pieces. */
static ReaderSettings_t settings;
static uint32_t tick = 5000U;
static uint8_t sent[20000];
static uint32_t sentLength;
static uint8_t reply[4096];
static uint16_t replyLength;
static unsigned closes;
static char command[2100];
static unsigned commandLength, commands;

const ReaderSettings_t *ReaderSettings_Get(void) { return &settings; }
uint8_t ReaderSettings_GetUploadMode(void) { return settings.uploadMode; }
uint32_t Time_GetTickMs(void) { return tick; }
uint32_t Configuration_Service_GetRecvTimeoutSeconds(void) { return 2U; }
uint8_t ActiveUpload_Transport_Close(void) { closes++; return 1U; }
uint16_t ActiveUpload_Transport_GetTxFreeSize(void) { return 700U; }
uint16_t ActiveUpload_Transport_Send(const uint8_t *data, uint16_t length)
{
    assert(sentLength + length < sizeof(sent));
    memcpy(sent + sentLength, data, length);
    sentLength += length;
    return length;
}
uint16_t ActiveUpload_Transport_Receive(uint8_t *data, uint16_t capacity)
{
    uint16_t n = replyLength < capacity ? replyLength : capacity;
    memcpy(data, reply, n);
    memmove(reply, reply + n, replyLength - n);
    replyLength = (uint16_t)(replyLength - n);
    return n;
}
static void on_byte(uint8_t byte)
{
    if(byte == '\n') { command[commandLength] = 0; commandLength = 0; commands++; return; }
    assert(commandLength < sizeof(command) - 1U);
    command[commandLength++] = (char)byte;
}
static void push(const void *data, size_t length)
{
    assert(replyLength + length <= sizeof(reply));
    memcpy(reply + replyLength, data, length);
    replyLength = (uint16_t)(replyLength + length);
}
static void publish(uint8_t flags, const char *topic, const char *payload)
{
    uint8_t p[4096];
    uint16_t n = 0;
    uint32_t rem = 2U + strlen(topic) + ((flags & 6U) ? 2U : 0U) + strlen(payload);
    p[n++] = (uint8_t)(0x30U | flags);
    n = (uint16_t)(n + MqttUpload_PutLength(&p[n], rem));
    n = (uint16_t)(n + MqttUpload_PutString(&p[n], topic));
    if(flags & 6U) { p[n++] = 0x12; p[n++] = 0x34; }
    memcpy(&p[n], payload, strlen(payload));
    push(p, n + strlen(payload));
}
static void run(unsigned n) { while(n--) { tick += 10U; MqttUpload_Task(); } }
static void login(void)
{
    uint8_t ip[4]; uint16_t port;
    tick += 61000U;
    assert(MqttUpload_GetTarget(ip, &port) && port == 1884U && ip[0] == 10U);
    sentLength = 0;
    run(1);
    assert(sent[0] == 0x10 && !MqttUpload_IsReady());
    sentLength = 0;
    push("\x20\x02\x00\x00", 4);
    run(1);
    assert(sent[0] == 0x82 && !MqttUpload_IsReady());
    push("\x90\x04\x00\x01\x01\x01", 6);
    sentLength = 0;
    run(1);
    assert(MqttUpload_IsReady());
}

int main(void)
{
    uint8_t ip[4], state, code, refused;
    uint16_t port;

    settings.uploadMode = READER_SETTINGS_UPLOAD_MQTT;
    settings.mqttIp[0] = 10U;
    settings.mqttPort = 1884U;
    settings.mqttKeepAlive = 60U;
    settings.mqttPubQos = 1U;
    settings.mqttUnicastQos = settings.mqttBroadcastQos = 1U;
    strcpy(settings.mqttUser, "gate");
    strcpy(settings.mqttPassword, "pw");
    strcpy(settings.mqttPubTopic, "readers/gate/tags");
    strcpy(settings.mqttUnicastTopic, "readers/gate/cmd");
    strcpy(settings.mqttBroadcastTopic, "readers/all/cmd");
    HttpUpload_Init(on_byte);
    MqttUpload_Init(on_byte);

    /* The old connection gets time to close before the first login. */
    assert(!MqttUpload_GetTarget(ip, &port));
    assert(!MqttUpload_Submit((const uint8_t *)"{}", 2));
    login();

    /* QoS 1 event: kept until its own acknowledgement. */
    const char event[] = "{\"event_type\":\"heart_beat\"}\n";
    assert(MqttUpload_Submit((const uint8_t *)event, sizeof(event) - 1) == sizeof(event) - 1);
    run(2);
    assert(sent[0] == 0x32 && memcmp(sent + 4, "readers/gate/tags", 17) == 0);
    assert(sentLength == 2 + 2 + 17 + 2 + sizeof(event) - 2 && sent[1] == sentLength - 2);
    uint8_t ack[4] = { 0x40, 2, sent[21], (uint8_t)(sent[22] + 1) };
    push(ack, 4); run(1);
    assert(MqttUpload_IsBusy());
    ack[3]--; push(ack, 4); run(1);
    assert(!MqttUpload_IsBusy());

    /* Unacknowledged event survives a lost connection and is matched by
     * its own packet id although the new SUBSCRIBE used another one. */
    assert(MqttUpload_Submit((const uint8_t *)event, sizeof(event) - 1));
    run(2);
    ack[2] = sent[sentLength - sizeof(event) + 2 - 2];
    ack[3] = sent[sentLength - sizeof(event) + 2 - 1];
    MqttUpload_OnDisconnected();
    assert(!MqttUpload_IsReady() && !MqttUpload_GetTarget(ip, &port));
    login();
    run(2);
    assert(sentLength != 0 && sent[0] == 0x32 && MqttUpload_IsBusy());
    push(ack, 4); run(1);
    assert(!MqttUpload_IsBusy());

    /* A maximum tag batch goes out in pieces, with a command arriving in
     * the middle: its PUBACK must wait for the end of the event. */
    static uint8_t big[8192];
    memset(big, 'x', sizeof(big));
    sentLength = 0;
    assert(MqttUpload_Submit(big, sizeof(big)) == sizeof(big));
    run(3);
    assert(sentLength > 0 && sentLength < sizeof(big));
    publish(2, "readers/gate/cmd", "{\"command_type\":\"pause_inventory\",\r\n\"command_data\":{}}");
    run(30);
    assert(commands == 1 && strstr(command, "pause_inventory"));
    uint32_t total = 1 + 2 + 2 + 17 + 2 + sizeof(big);
    assert(sentLength == total + 4 && sent[total] == 0x40 && sent[total + 2] == 0x12 && sent[total + 3] == 0x34);
    ack[2] = sent[22]; ack[3] = sent[23]; push(ack, 4); run(1);
    assert(!MqttUpload_IsBusy());

    /* Two packets in one read, split reads, QoS 0. */
    publish(0, "readers/all/cmd", "{\"command_type\":\"a\"}");
    publish(0, "readers/all/cmd", "{\"command_type\":\"b\"}");
    run(1);
    assert(commands == 3 && strstr(command, "\"b\""));

    /* Ignored: retained command, own event, oversized, empty. */
    publish(1, "readers/gate/cmd", "{\"command_type\":\"reboot\"}");
    publish(0, "readers/gate/tags", "{\"event_type\":\"command_reply\",\"event_data\":{\"command_type\":\"reboot\"}}");
    publish(0, "t", "");
    static char huge[2400];
    memset(huge, ' ', sizeof(huge) - 1);
    memcpy(huge, "{\"command_type\"", 15);
    publish(0, "t", huge);
    run(10);
    assert(commands == 3 && MqttUpload_IsReady());

    /* Keepalive: ping at half time, then give up without an answer. */
    sentLength = 0;
    tick += 30000U; run(1);
    assert(sentLength == 2 && sent[0] == 0xC0);
    push("\xD0\x00", 2); run(1);
    assert(MqttUpload_IsReady());
    tick += 30000U; run(1);
    closes = 0; tick += 20000U; run(1);
    assert(closes == 1 && !MqttUpload_IsReady());

    /* Refused login: reported, and the delay grows. */
    tick += 2000U;
    uint32_t first = 0, second = 0;
    for(unsigned i = 0; i < 2; i++)
    {
        while(!MqttUpload_GetTarget(ip, &port)) tick += 10U;
        run(1);
        push("\x20\x02\x00\x04", 4);
        run(1);
        MqttUpload_GetStatus(&state, &code, &refused);
        assert(state == MQTT_UPLOAD_OFFLINE && code == 4);
        uint32_t from = tick;
        while(!MqttUpload_GetTarget(ip, &port)) tick += 10U;
        if(i == 0) first = tick - from; else second = tick - from;
    }
    assert(second > first);

    /* Back to HTTP: nothing of the MQTT queue is left behind. */
    login();
    assert(MqttUpload_Submit((const uint8_t *)event, sizeof(event) - 1));
    settings.uploadMode = READER_SETTINGS_UPLOAD_HTTP;
    strcpy(settings.httpUrl, "http://192.168.1.1/tags");
    (void)HttpUpload_Configure();
    MqttUpload_Configure();
    assert(!HttpUpload_IsBusy() && !MqttUpload_IsReady());

    puts("MQTT upload host test passed");
    return 0;
}
