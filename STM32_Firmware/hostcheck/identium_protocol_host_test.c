#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "../Firmware/Protocol/identium_protocol.h"
#include "../Firmware/Protocol/identium_command.h"

static uint32_t g_tick = 0U;
static uint8_t g_connected = 1U;
static uint32_t g_heartbeatSeconds = 10U;
static uint8_t g_inventoryRunning = 1U;

static char g_tx[64][8200];
static uint32_t g_sbuf = 1580U;
static uint8_t g_aggregate = 0U;
static uint16_t g_txSpace = 2048U;
static uint8_t g_http = 0U;          /* HTTP upload selected */
static uint32_t g_httpRttMs = 0U;    /* simulated POST round trip */
static uint32_t g_httpBusyUntil = 0U;
static uint16_t g_httpMaxBatch = 0U;  /* largest tag_read POST seen */
static uint16_t g_txLen[64];
static uint16_t g_txCount = 0U;
static uint32_t g_commandCount = 0U;
static char g_lastCommand[128];

void Identium_Command_Init(void) {}
void Identium_Command_Task(uint32_t nowMs) { (void)nowMs; }

void Identium_Command_ProcessJson(
    const char *json,
    Identium_CommandReplyCallback_t replyCallback
)
{
    (void)replyCallback;
    g_commandCount++;
    strncpy(g_lastCommand, json, sizeof(g_lastCommand)-1U);
    g_lastCommand[sizeof(g_lastCommand)-1U] = '\0';
}

const char *ReaderSettings_GetName(void) { return "RFID-F429-DEV"; }
uint32_t Time_GetTickMs(void) { return g_tick; }
uint64_t Time_GetEpochMs(void) { return 1789981401488ULL + g_tick; }

uint32_t Configuration_Service_GetHeartbeatSeconds(void) { return g_heartbeatSeconds; }
uint8_t Configuration_Service_GetRemoteCmdReply(void) { return 1U; }
uint32_t Configuration_Service_GetSBufSize(void) { return g_sbuf; }
uint32_t Configuration_Service_GetRecvTimeoutSeconds(void) { return 10U; }
uint32_t Configuration_Service_GetClearBufferTimeSeconds(void) { return 8U; }
uint8_t Configuration_Service_GetDataAggregationMode(void) { return g_aggregate; }
uint32_t Configuration_Service_GetDataAggregationTimeMs(void) { return 1000U; }
uint32_t Configuration_Service_GetNetworkWatchdogMinutes(void) { return 0U; }
uint32_t Configuration_Service_GetInventoryWatchdogMinutes(void) { return 0U; }
uint8_t Configuration_Service_IsEventEnabled(uint8_t eventCode) {
    return ((eventCode == 1U) || (eventCode == 2U) || (eventCode == 3U)) ? 1U : 0U;
}
const char *Configuration_Service_GetCusParam(void) { return ""; }
const uint8_t *Configuration_Service_GetTagJsonFormat(uint8_t *count) {
    static const uint8_t format[] = {1U, 2U, 5U, 8U};
    if(count != NULL) *count = (uint8_t)sizeof(format);
    return format;
}
uint8_t SILION_Application_IsInventoryRunning(void) { return g_inventoryRunning; }

void NVIC_SystemReset(void) { assert(0 && "unexpected reset"); }

uint16_t ActiveUpload_Transport_GetTxFreeSize(void) { return g_txSpace; }
uint8_t ActiveUpload_Transport_IsConnected(void) { return g_connected; }
uint8_t ActiveUpload_Transport_IsMessageMode(void) { return g_http; }
uint8_t ActiveUpload_Transport_IsMessageBusy(void)
{
    return (g_http && ((int32_t)(g_tick - g_httpBusyUntil) < 0)) ? 1U : 0U;
}
uint16_t ActiveUpload_Transport_SendComplete(const uint8_t *buffer, uint16_t length)
{
    if(g_http)
    {
        assert(ActiveUpload_Transport_IsMessageBusy() == 0U || strstr((const char *)buffer, "tag_read") == NULL);
        g_httpBusyUntil = g_tick + g_httpRttMs;
    }
    if(!g_http) assert(length <= g_txSpace);
    assert(g_txCount < 64U);
    assert(length < sizeof(g_tx[0]));
    memcpy(g_tx[g_txCount], buffer, length);
    g_tx[g_txCount][length] = '\0';
    g_txLen[g_txCount] = length;
    g_txCount++;
    return length;
}

static void reset_tx(void)
{
    g_txCount = 0U;
    memset(g_txLen, 0, sizeof(g_txLen));
}

static SILION_Tag_t make_tag(uint8_t value)
{
    SILION_Tag_t tag;
    memset(&tag, 0, sizeof(tag));
    tag.epcLengthBytes = 12U;
    for(uint16_t i = 0U; i < tag.epcLengthBytes; i++)
        tag.epc[i] = (uint8_t)(value + i);
    tag.antenna = 1U;
    tag.readCount = 2U;
    tag.rssi = -59;
    tag.frequencyKHz = 865700U;
    return tag;
}

static void test_framing(void)
{
    const char *fragment1 = "garbage-prefix ";
    const char *fragment2 = "{\"command_type\":\"get_gpi\",\"command_data\":{}}\n";

    g_commandCount = 0U;
    memset(g_lastCommand, 0, sizeof(g_lastCommand));

    for(const char *p = fragment1; *p; ++p) Identium_Protocol_PushTcpByte((uint8_t)*p);
    for(size_t i = 0U; i < 17U; i++) Identium_Protocol_PushTcpByte((uint8_t)fragment2[i]);
    for(size_t i = 17U; fragment2[i]; i++) Identium_Protocol_PushTcpByte((uint8_t)fragment2[i]);

    assert(g_commandCount == 1U);
    assert(strcmp(g_lastCommand, "{\"command_type\":\"get_gpi\",\"command_data\":{}}") == 0);

    /* Oversized line is discarded, and the next line still works. */
    g_commandCount = 0U;
    for(size_t i = 0U; i < 2201U; i++) Identium_Protocol_PushTcpByte((uint8_t)'A');
    Identium_Protocol_PushTcpByte((uint8_t)'\n');
    for(const char *p = fragment2; *p; ++p) Identium_Protocol_PushTcpByte((uint8_t)*p);
    assert(g_commandCount == 1U);
}

static void test_tag_queue(void)
{
    SILION_Tag_t tag = make_tag(0x10U);
    reset_tx();
    g_tick = 100U;

    assert(Identium_Protocol_ReportTag(&tag) == 1U);
    assert(g_txCount == 0U);

    Identium_Protocol_Task();

    assert(g_txCount >= 1U);
    assert(strstr(g_tx[0], "\"event_type\":\"heart_beat\"") != NULL);
    assert(g_txCount >= 2U);
    assert(strstr(g_tx[1], "\"event_type\":\"tag_read\"") != NULL);
    assert(strstr(g_tx[1], "\"ep\":\"101112131415161718191A1B\"") != NULL);
    assert(g_txLen[1] <= 1580U);
}

static void test_disconnect_buffer_and_stale(void)
{
    SILION_Tag_t oldTag = make_tag(0x20U);
    SILION_Tag_t newTag = make_tag(0x40U);

    Identium_Protocol_Init();
    reset_tx();
    g_connected = 0U;
    g_tick = 1000U;

    assert(Identium_Protocol_ReportTag(&oldTag) == 1U);
    Identium_Protocol_Task();
    assert(g_txCount == 0U);

    /* Older than the configured 8 second stale-data window. */
    g_tick += 9000U;
    Identium_Protocol_Task();

    g_connected = 1U;
    g_tick += 100U;
    assert(Identium_Protocol_ReportTag(&newTag) == 1U);
    reset_tx();
    Identium_Protocol_Task();

    for(uint16_t i = 0U; i < g_txCount; i++)
    {
        if(strstr(g_tx[i], "\"event_type\":\"tag_read\"") != NULL)
        {
            assert(strstr(g_tx[i], "404142434445464748494A4B") != NULL);
            assert(strstr(g_tx[i], "202122232425262728292A2B") == NULL);
        }
    }
}

/* Tag whose first two EPC bytes carry an index, so uploads can be
 * checked for order and loss. */
static SILION_Tag_t make_indexed_tag(uint16_t index, uint8_t epcLength)
{
    SILION_Tag_t tag = make_tag(0x00U);
    tag.epcLengthBytes = epcLength;
    for(uint16_t i = 0U; i < epcLength; i++)
        tag.epc[i] = (uint8_t)(0xA0U + i);
    tag.epc[0] = (uint8_t)(index >> 8U);
    tag.epc[1] = (uint8_t)index;
    tag.antenna = (uint8_t)(1U + (index % 4U));
    tag.rssi = (int8_t)(-(int)(index % 80U));
    tag.frequencyKHz = 902000U + index;
    return tag;
}

/* Runs the protocol until the queue is flushed and returns the uploaded
 * tag indices in order. Checks every EPC and field on the way. */
static uint16_t collect_uploaded(uint16_t *indices, uint16_t max, uint8_t epcLength)
{
    uint16_t found = 0U;

    for(int round = 0; round < 200; round++)
    {
        reset_tx();
        g_tick += 10U;
        Identium_Protocol_Task();

        for(uint16_t m = 0U; m < g_txCount; m++)
        {
            const char *p = g_tx[m];

            if(strstr(p, "\"event_type\":\"tag_read\"") == NULL)
                continue;

            assert(g_txLen[m] <= 1580U);

            while((p = strstr(p, "\"ep\":\"")) != NULL)
            {
                unsigned int index;
                unsigned int at;
                int ri;
                unsigned long fq;
                const char *epc = p + 6;
                const char *end = strchr(epc, '"');

                assert(end != NULL);
                assert((size_t)(end - epc) == (size_t)epcLength * 2U);
                assert(sscanf(epc, "%4x", &index) == 1);

                for(uint16_t i = 2U; i < epcLength; i++)
                {
                    unsigned int b;
                    assert(sscanf(epc + i * 2U, "%2x", &b) == 1);
                    assert(b == (unsigned int)(0xA0U + i));
                }

                assert(sscanf(end, "\",\"at\":%u,\"rc\":2,\"ri\":%d,\"fq\":%lu",
                              &at, &ri, &fq) == 3);
                assert(at == 1U + (index % 4U));
                assert(ri == -(int)(index % 80U));
                assert(fq == 902000UL + index);

                assert(found < max);
                indices[found++] = (uint16_t)index;
                p = end;
            }
        }

        if(g_txCount == 0U)
            break;
    }

    return found;
}

/* Fills the queue while offline, then checks that exactly the newest
 * tags that fit are uploaded, in order. */
static void check_offline_backlog(uint16_t pushed, uint8_t epcLength, uint16_t expectKept)
{
    static uint16_t indices[1024];
    uint16_t found;

    Identium_Protocol_Init();
    g_connected = 0U;
    g_tick = 50000U;

    for(uint16_t i = 0U; i < pushed; i++)
    {
        SILION_Tag_t tag = make_indexed_tag(i, epcLength);
        assert(Identium_Protocol_ReportTag(&tag) == 1U);
    }

    g_connected = 1U;
    found = collect_uploaded(indices, 1024U, epcLength);

    assert(found == expectKept);
    for(uint16_t i = 0U; i < found; i++)
        assert(indices[i] == (uint16_t)(pushed - expectKept + i));
}

static void test_packed_tag_queue(void)
{
    static uint16_t indices[4096];

    /* 96-bit EPCs: the 256-tag limit applies, newest kept. */
    check_offline_backlog(300U, 12U, 256U);
    /* 128-bit EPCs: 28-byte records, still 256 tags. */
    check_offline_backlog(256U, 16U, 256U);
    /* 496-bit EPCs: 74-byte records, the 8 KB ring holds 110. */
    check_offline_backlog(200U, 62U, 110U);

    /* Streaming while connected: push and flush in uneven steps so the
     * ring offsets wrap many times; nothing may be lost or reordered. */
    Identium_Protocol_Init();
    g_connected = 1U;
    g_tick = 90000U;
    {
        uint16_t next = 0U;
        uint16_t total = 0U;

        for(uint16_t burst = 0U; burst < 120U; burst++)
        {
            uint16_t n = (uint16_t)(5U + (burst * 7U) % 23U);
            for(uint16_t i = 0U; i < n; i++)
            {
                SILION_Tag_t tag = make_indexed_tag(next++, 12U);
                assert(Identium_Protocol_ReportTag(&tag) == 1U);
            }
            total = (uint16_t)(total + collect_uploaded(&indices[total],
                                                        (uint16_t)(4096U - total), 12U));
        }

        assert(total == next);
        for(uint16_t i = 0U; i < total; i++)
            assert(indices[i] == i);
    }
}

static uint16_t count_tags(const char *message)
{
    uint16_t n = 0U;
    for(const char *p = message; (p = strstr(p, "\"ep\":")) != NULL; p++) n++;
    return n;
}

/* Reads tags at a fixed rate for a while, uploading over a simulated HTTP
 * server, and returns how many tags reached the server. */
static uint32_t run_http(uint32_t tags, uint32_t readEveryMs, uint32_t rttMs)
{
    uint32_t uploaded = 0U;
    uint32_t read = 0U;

    g_http = 1U;
    g_httpRttMs = rttMs;
    g_httpBusyUntil = g_tick;
    g_connected = 1U;

    /* Read for tags * readEveryMs, then give the upload 30 s to drain. */
    const uint32_t end = g_tick + (tags * readEveryMs) + 30000U;

    while(g_tick != end)
    {
        if((read < tags) && ((g_tick % readEveryMs) == 0U))
        {
            SILION_Tag_t tag = make_indexed_tag((uint16_t)read, 12U);
            assert(Identium_Protocol_ReportTag(&tag) == 1U);
            read++;
        }

        reset_tx();
        Identium_Protocol_Task();
        for(uint16_t i = 0U; i < g_txCount; i++)
        {
            if(strstr(g_tx[i], "\"tag_read\"") != NULL)
            {
                uint16_t n = count_tags(g_tx[i]);
                assert(g_txLen[i] <= 8192U);
                if(n > g_httpMaxBatch) g_httpMaxBatch = n;
                uploaded += n;
            }
        }
        g_tick++;
    }

    g_http = 0U;
    return uploaded;
}

static void test_http_batches(void)
{
    uint32_t dropped = Identium_Protocol_GetTagsDropped();
    uint32_t expired = Identium_Protocol_GetTagsExpired();
    uint32_t uploaded;

    /* 200 tag reads/s for 10 s against a 400 ms server round trip: with
     * 4 tags per POST only ~10 tags/s got through; batching keeps up
     * (about 80 tags per POST here). */
    g_tick = 10000000U;
    uploaded = run_http(2000U, 5U, 400U);
    printf("http: 2000 read, %lu uploaded, dropped %lu, expired %lu, largest POST %u tags\n",
        (unsigned long)uploaded,
        (unsigned long)(Identium_Protocol_GetTagsDropped() - dropped),
        (unsigned long)(Identium_Protocol_GetTagsExpired() - expired),
        (unsigned int)g_httpMaxBatch);
    assert(uploaded == 2000U);
    assert(g_httpMaxBatch > 4U);
    assert(Identium_Protocol_GetTagsDropped() == dropped);
    assert(Identium_Protocol_GetTagsExpired() == expired);

    /* A server too slow to keep up: losses show in the counters. */
    g_tick = 20000000U;
    uploaded = run_http(2000U, 1U, 20000U);
    printf("http slow server: 2000 read, %lu uploaded, dropped %lu, expired %lu\n",
        (unsigned long)uploaded,
        (unsigned long)(Identium_Protocol_GetTagsDropped() - dropped),
        (unsigned long)(Identium_Protocol_GetTagsExpired() - expired));
    assert(uploaded < 2000U);
    assert(uploaded +
           (Identium_Protocol_GetTagsDropped() - dropped) +
           (Identium_Protocol_GetTagsExpired() - expired) == 2000U);
}

static void test_oversized_tcp_batch(void)
{
    g_tick = 30000000U;
    g_sbuf = 8192U;
    g_aggregate = 1U;
    g_txSpace = 2048U;
    Identium_Protocol_Init();
    for(unsigned i = 0; i < 64; ++i)
    {
        SILION_Tag_t tag = make_tag((uint8_t)i);
        assert(Identium_Protocol_ReportTag(&tag));
    }
    unsigned delivered = 0;
    for(unsigned i = 0; i < 6; ++i)
    {
        g_tick += 1000U;
        reset_tx();
        Identium_Protocol_Task();
        for(unsigned j = 0; j < g_txCount; ++j)
            if(strstr(g_tx[j], "tag_read")) delivered += count_tags(g_tx[j]);
    }
    assert(delivered == 64U);
    g_sbuf = 1580U;
    g_aggregate = 0U;
}

int main(void)
{
    Identium_Protocol_Init();
    test_framing();
    test_tag_queue();
    test_disconnect_buffer_and_stale();
    test_packed_tag_queue();
    test_http_batches();
    test_oversized_tcp_batch();
    printf("HOST PROTOCOL TEST: PASS\n");
    return 0;
}
