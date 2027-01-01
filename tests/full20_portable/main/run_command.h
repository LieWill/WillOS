#ifndef WILLOS_BENCH_RUN_COMMAND_H
#define WILLOS_BENCH_RUN_COMMAND_H

#include <stdbool.h>
#include <string.h>

/* A complete, explicit ASCII RUN + 32 lowercase hex digits. Malformed or
 * overflowing lines never arm; one valid command per boot, even with CRLF. */
typedef struct {
    char line[36];
    unsigned used;
    bool invalid, armed;
} bench_run_command_t;

static inline bool bench_run_feed(bench_run_command_t *p, int c, char nonce[33]) {
    if (p->armed || c < 0) return false;
    if (c == '\r' || c == '\n') {
        bool valid = !p->invalid && p->used == sizeof p->line &&
                     !memcmp(p->line, "RUN ", 4);
        bool nonzero = false;
        for (unsigned i = 4; valid && i < sizeof p->line; ++i) {
            char x = p->line[i];
            valid = (x >= '0' && x <= '9') || (x >= 'a' && x <= 'f');
            nonzero |= x != '0';
        }
        p->used = 0;
        p->invalid = false;
        if (valid && nonzero) {
            memcpy(nonce, p->line + 4, 32);
            nonce[32] = '\0';
            p->armed = true;
            return true;
        }
    } else if (!p->invalid && p->used < sizeof p->line) {
        p->line[p->used++] = (char)c;
    } else {
        p->invalid = true;
    }
    return false;
}

typedef struct { char line[40]; unsigned used; bool invalid, armed; } bench_full_run_command_t;
static inline bool bench_full_run_feed(bench_full_run_command_t *p,int c,char nonce[33],unsigned *phy,unsigned *scratch){
    if(p->armed||c<0)return false;
    if(c=='\r'||c=='\n'){
       bool valid=!p->invalid&&p->used==sizeof p->line&&p->line[36]==' '&&
          p->line[37]=='6'&&p->line[38]==' '&&p->line[39]=='Y';
       if(valid){
           bench_run_command_t q={0};
           for(unsigned i=0;i<36;++i)bench_run_feed(&q,p->line[i],nonce);
           if(bench_run_feed(&q,'\n',nonce)){
               *phy=(unsigned)(p->line[37]-'0');*scratch=p->line[39]=='X'?1u:2u;p->armed=true;return true;
           }
       }
       p->used=0;p->invalid=false;
    }else if(!p->invalid&&p->used<sizeof p->line)p->line[p->used++]=(char)c;
    else p->invalid=true;
    return false;
}
#endif
