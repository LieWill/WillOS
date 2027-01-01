#pragma once
#include <stdint.h>
enum { WST_APP=1,WST_Q,WST_SUBMIT,WST_TXCB,WST_RX,WST_DISPATCH,WST_BUS,WST_RESUME,
       WST_H_TX,WST_H_RX,WST_CREDIT,WST_RETRY,WST_TICK,WST_OWNER,WST_FINISH,
       WST_REJECT,WST_LINK,WST_CB_UNMAPPED,WST_ACTION,WST_EARLY,WST_CB_FRAME,WST_BEGIN };
#ifdef WILL_SHORT_TRACE
uint32_t will_st_time(void);
unsigned will_st_mode(void);void will_st_set(unsigned);
void will_st_queue_short(void);int will_st_take_short(void);
void will_st_record(unsigned event,unsigned type,uint32_t tx,uint32_t aux,uint32_t time_us);
#define WST(e,t,i,a) will_st_record(e,t,i,a,will_st_time())
#define WSTAT(e,t,i,a,ts) will_st_record(e,t,i,a,ts)
#else
#define WST(e,t,i,a) ((void)0)
#define WSTAT(e,t,i,a,ts) ((void)0)
#endif
