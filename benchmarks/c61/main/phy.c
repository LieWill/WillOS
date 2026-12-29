// Isolated encrypted unicast probe. Host serializes both directions.
#include "pair.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

enum { BURSTS=64, WIDTH=4, LEN=1470 };
static uint8_t packet[LEN];
static esp_now_peer_info_t peer = {
#if BENCH_NODE == 1
    .peer_addr=MAC_2,
#else
    .peer_addr=MAC_1,
#endif
    .ifidx=WIFI_IF_STA, .channel=BENCH_CHANNEL, .encrypt=true, .lmk=BENCH_LMK
};
static esp_now_rate_config_t rates[] = {
    {.phymode=WIFI_PHY_MODE_11G,.rate=WIFI_PHY_RATE_24M},
    {.phymode=WIFI_PHY_MODE_11G,.rate=WIFI_PHY_RATE_54M},
    {.phymode=WIFI_PHY_MODE_HT20,.rate=WIFI_PHY_RATE_MCS7_SGI},
    {.phymode=WIFI_PHY_MODE_HE20,.rate=WIFI_PHY_RATE_MCS9_SGI},
    {.phymode=WIFI_PHY_MODE_HT40,.rate=WIFI_PHY_RATE_MCS7_SGI},
};
static TaskHandle_t owner;
static unsigned slot, failed, mismatch, actual;
static bool ready;
static portMUX_TYPE lock=portMUX_INITIALIZER_UNLOCKED;
typedef struct {
    unsigned count, dup, bad, fmt, sig, sig2, rate, second, changes;
    int rssi;
    bool seen[BURSTS*WIDTH];
} sample_t;
static sample_t rx;
static void received(const esp_now_recv_info_t *info,const uint8_t *p,int n) {
    if (!info || !info->rx_ctrl || memcmp(info->src_addr,peer.peer_addr,6) || n!=LEN) return;
    const wifi_pkt_rx_ctrl_t *c=info->rx_ctrl;
    portENTER_CRITICAL(&lock);
    if (p[0]!=slot || p[2]!=0xad) rx.bad++;
    else if (rx.seen[p[1]]) rx.dup++;
    else {
        rx.seen[p[1]]=true;
        if (!rx.count) {
            rx.fmt=c->cur_bb_format; rx.sig=c->he_siga1; rx.sig2=c->he_siga2;
            rx.rate=c->rate; rx.second=c->second;
        } else if (rx.fmt!=c->cur_bb_format || rx.rate!=c->rate ||
                   (rx.fmt==2 && ((rx.sig^c->he_siga1)&0xff)) ||
                   (rx.fmt==4 && ((rx.sig^c->he_siga1)&0x78))) rx.changes++;
        rx.count++; rx.rssi+=c->rssi;
    }
    portEXIT_CRITICAL(&lock);
}
static void sent(const esp_now_send_info_t *info,esp_now_send_status_t status) {
    failed+=status!=ESP_NOW_SEND_SUCCESS;
    actual=info ? info->rate : 255;
    mismatch+=actual!=rates[slot].rate;
    xTaskNotifyGive(owner);
}
static esp_err_t configure(unsigned i) {
    bool wide=i==4;
    uint8_t protocols=WIFI_PROTOCOL_11B|WIFI_PROTOCOL_11G|WIFI_PROTOCOL_11N;
    if(i==3) protocols|=WIFI_PROTOCOL_11AX;
    esp_err_t e=esp_wifi_set_protocol(WIFI_IF_STA,protocols);
    if(!e) e=esp_wifi_set_bandwidth(WIFI_IF_STA,wide ? WIFI_BW40 : WIFI_BW20);
    if(!e) e=esp_wifi_set_channel(BENCH_CHANNEL,wide ? WIFI_SECOND_CHAN_ABOVE : WIFI_SECOND_CHAN_NONE);
    if(!e) e=esp_now_set_peer_rate_config(peer.peer_addr,&rates[i]);
    return e;
}
static int cmp(const void *a,const void *b) {return *(const int*)a-*(const int*)b;}
static void transmit(void) {
    int times[BURSTS];
    failed=mismatch=0;
    packet[0]=slot;
    int64_t begin=esp_timer_get_time();
    for(int b=0;b<BURSTS;b++){
        int64_t start=esp_timer_get_time();
        for(int f=0;f<WIDTH;f++){
            packet[1]=b*WIDTH+f;
            esp_err_t rc=esp_now_send(peer.peer_addr,packet,LEN);
            if(rc) { printf("PHY_TX error=%d\n",rc); ready=false; abort(); }
        }
        for(int f=0;f<WIDTH;f++)
            if(!ulTaskNotifyTake(pdFALSE,pdMS_TO_TICKS(1000))) {
                puts("PHY_TX timeout"); ready=false; abort();
            }
        times[b]=(int)(esp_timer_get_time()-start);
    }
    int elapsed=(int)(esp_timer_get_time()-begin);
    qsort(times,BURSTS,sizeof(int),cmp);
    printf("PHY_TX slot=%u n=%u fail=%u mismatch=%u actual=%u us=%d p50=%d p95=%d max=%d\n",
           slot,BURSTS*WIDTH,failed,mismatch,actual,elapsed,times[31],times[60],times[63]);
}
void app_main(void) {
    owner=xTaskGetCurrentTaskHandle();
    memset(packet,0xad,sizeof packet);
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t init=WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable=0;
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    // HE MCS8/9 reception is disabled by default. Keep the override in RAM.
    wifi_config_t sta={0};
    sta.sta.he_mcs9_enabled=1;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA,&sta));
    ESP_ERROR_CHECK(esp_wifi_get_config(WIFI_IF_STA,&sta));
    printf("PHY_MCS9 enabled=%u\n", (unsigned)sta.sta.he_mcs9_enabled);
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_set_channel(BENCH_CHANNEL,WIFI_SECOND_CHAN_NONE));
    ESP_ERROR_CHECK(esp_now_init());
    const uint8_t pmk[]=BENCH_PMK;
    ESP_ERROR_CHECK(esp_now_set_pmk(pmk));
    ESP_ERROR_CHECK(esp_now_add_peer(&peer));
    ESP_ERROR_CHECK(esp_now_register_recv_cb(received));
    ESP_ERROR_CHECK(esp_now_register_send_cb(sent));
    printf("PHY_READY node=%d\n",BENCH_NODE);
    for(;;) {
        int ch=getchar();
        if(ch==EOF){clearerr(stdin);vTaskDelay(1);continue;}
        if(ch=='?') printf("PHY_READY node=%d\n",BENCH_NODE);
        else if(ch>='0' && ch<='4'){
            portENTER_CRITICAL(&lock);
            slot=ch-'0'; memset(&rx,0,sizeof rx);
            portEXIT_CRITICAL(&lock);
            esp_err_t rc=configure(slot);
            ready=rc==ESP_OK;
            wifi_bandwidth_t bw=0;
            esp_wifi_get_bandwidth(WIFI_IF_STA,&bw);
            printf("PHY_CFG slot=%u bw=%d requested=%d rc=%d\n",slot,bw,rates[slot].rate,rc);
        } else if(ch=='T' && ready) transmit();
        else if(ch=='R'){
            portENTER_CRITICAL(&lock);
            sample_t s=rx;
            portEXIT_CRITICAL(&lock);
            printf("PHY_RX slot=%u n=%u dup=%u bad=%u fmt=%u rate=%u sig=%08x sig2=%04x second=%u changes=%u rssi=%d\n",
                   slot,s.count,s.dup,s.bad,s.fmt,s.rate,s.sig,s.sig2,s.second,s.changes,s.count?s.rssi/(int)s.count:0);
        }
        fflush(stdout);
    }
}
