#include "event_log.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static event_t s_ring[EVENT_LOG_SIZE];
static uint32_t s_seq;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

void event_log_add(event_type_t type, int ch, int arg)
{
    const uint32_t uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    portENTER_CRITICAL(&s_mux);
    event_t *e = &s_ring[s_seq % EVENT_LOG_SIZE];
    e->seq = ++s_seq;
    e->uptime_s = uptime_s;
    e->type = (uint8_t)type;
    e->ch = (int8_t)ch;
    e->arg = (int16_t)arg;
    portEXIT_CRITICAL(&s_mux);
}

uint32_t event_log_seq(void)
{
    portENTER_CRITICAL(&s_mux);
    const uint32_t seq = s_seq;
    portEXIT_CRITICAL(&s_mux);
    return seq;
}

int event_log_get(event_t *out, int max)
{
    int n = 0;
    portENTER_CRITICAL(&s_mux);
    while (n < max && n < EVENT_LOG_SIZE && (uint32_t)n < s_seq) {
        out[n] = s_ring[(s_seq - 1 - n) % EVENT_LOG_SIZE];
        n++;
    }
    portEXIT_CRITICAL(&s_mux);
    return n;
}

const char *event_log_type_name(int type)
{
    static const char *const names[] = {
        "boot", "on", "off", "guard", "auto_start", "auto_end", "sensor", "schedule_skip", "preset",
        "cleaned",
    };
    return type >= 0 && type < (int)(sizeof(names) / sizeof(names[0])) ? names[type] : "unknown";
}
