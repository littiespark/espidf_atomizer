#include "dns_server.h"

#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "dns";

#define DNS_PORT        53
#define DNS_MAX_LEN     512     // UDP DNS 报文上限
#define DNS_HEADER_LEN  12
#define DNS_TTL_S       30

static atomic_bool s_enabled;
static uint32_t s_ip;           // 网络字节序

// 找到第一个问题的结尾 (含 QTYPE 和 QCLASS). 报文有问题返回 0.
static int question_end(const uint8_t *msg, int len)
{
    int pos = DNS_HEADER_LEN;
    while (pos < len) {
        const uint8_t label = msg[pos];
        if (label == 0) {
            pos += 1 + 4;               // 结束符 + QTYPE + QCLASS
            return pos <= len ? pos : 0;
        }
        if (label > 63) {
            return 0;                   // 查询里不应该出现压缩指针
        }
        pos += 1 + label;
    }
    return 0;
}

// 在 msg 里就地把查询改成应答. 返回应答长度; 不应答返回 0.
static int build_reply(uint8_t *msg, int len)
{
    if (len < DNS_HEADER_LEN + 5) {
        return 0;
    }
    const bool is_query = (msg[2] & 0x80) == 0;
    const int opcode = (msg[2] >> 3) & 0x0F;
    const int qdcount = (msg[4] << 8) | msg[5];
    if (!is_query || opcode != 0 || qdcount != 1) {
        return 0;
    }
    const int end = question_end(msg, len);
    if (end == 0) {
        return 0;
    }
    const int qtype = (msg[end - 4] << 8) | msg[end - 3];
    const int qclass = (msg[end - 2] << 8) | msg[end - 1];
    const bool answer = qtype == 1 && qclass == 1;      // A, IN

    msg[2] = 0x84 | (msg[2] & 0x01);    // 应答, 权威, 保留 RD
    msg[3] = 0x00;                      // 无错误. 其他类型 (如 AAAA) 回空应答
    msg[6] = 0;
    msg[7] = answer ? 1 : 0;            // ANCOUNT
    memset(&msg[8], 0, 4);              // NSCOUNT, ARCOUNT (丢掉 EDNS 附加段)

    int pos = end;
    if (answer) {
        if (pos + 16 > DNS_MAX_LEN) {
            return 0;
        }
        const uint8_t rr[12] = {
            0xC0, DNS_HEADER_LEN,       // 名字: 指向问题里的名字
            0x00, 0x01, 0x00, 0x01,     // A, IN
            0x00, 0x00, 0x00, DNS_TTL_S,
            0x00, 0x04,
        };
        memcpy(&msg[pos], rr, sizeof(rr));
        memcpy(&msg[pos + sizeof(rr)], &s_ip, 4);
        pos += sizeof(rr) + 4;
    }
    return pos;
}

static void dns_task(void *arg)
{
    static uint8_t msg[DNS_MAX_LEN];

    while (true) {
        const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock < 0) {
            ESP_LOGE(TAG, "socket 创建失败");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        struct sockaddr_in addr = {
            .sin_family = AF_INET,
            .sin_port = htons(DNS_PORT),
            .sin_addr.s_addr = htonl(INADDR_ANY),
        };
        if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            ESP_LOGE(TAG, "绑定 53 端口失败");
            close(sock);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        while (true) {
            struct sockaddr_in from;
            socklen_t from_len = sizeof(from);
            const int len = recvfrom(sock, msg, sizeof(msg), 0, (struct sockaddr *)&from, &from_len);
            if (len < 0) {
                break;                  // 重新建 socket
            }
            if (!atomic_load(&s_enabled)) {
                continue;
            }
            // 只应答热点网段 (/24) 里的客户端.
            if ((from.sin_addr.s_addr ^ s_ip) & htonl(0xFFFFFF00)) {
                continue;
            }
            const int reply_len = build_reply(msg, len);
            if (reply_len > 0) {
                sendto(sock, msg, reply_len, 0, (struct sockaddr *)&from, from_len);
            }
        }
        close(sock);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

esp_err_t dns_server_start(uint32_t ip)
{
    s_ip = ip;
    return xTaskCreate(dns_task, "dns", 3072, NULL, 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void dns_server_set_enabled(bool enabled)
{
    atomic_store(&s_enabled, enabled);
}
