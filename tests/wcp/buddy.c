#include <assert.h>
#include <stdio.h>
#include "willos/mmu/buddy.h"

int main(void) {
    assert(will_buddy_take(0,0)==16);
    assert(will_buddy_take(0xfffcu,3)==2);
    assert(will_buddy_take(0xfffdu,2)==0);
    for (unsigned mask=1; mask<=65535; ++mask) {
        unsigned i=will_buddy_take(mask,0);
        assert(mask & (1u<<i));
        will_regions_t r={.eligible=mask,.pinned=1u<<i};
        unsigned j=31-__builtin_clz(mask);
        will_region_set(&r,j,true);
        unsigned covered=0;
        for (int k=0;k<3;k++) {
            will_block_t b=r.slot[k];
            if (!b.count) continue;
            assert(!(b.count&(b.count-1)) && !(b.first&(b.count-1)));
            unsigned bits=will_bits(b.first,b.count);
            assert(!(covered&bits));
            covered|=bits;
        }
        assert(covered==r.allowed && !(covered&~mask));
        assert((covered&r.pinned) && (covered&(1u<<j)));
        if (j!=i) {
            will_region_set(&r,j,false);
            assert(!(r.allowed&(1u<<j)) && (r.allowed&r.pinned));
        }
    }
    will_regions_t r={0};
    for(unsigned i=0;i<8;i++) will_region_set(&r,i,true);
    assert(r.slot[0].count==8);
    will_region_set(&r,3,false);
    assert(r.allowed==0xf7);
    r=(will_regions_t){0};
    for(unsigned i=0;i<8;i+=2) will_region_set(&r,i,true);
    assert(r.allowed==0x54 && r.eligible==0x55);
    will_region_set(&r,0,true);
    assert(r.allowed==0x51);
    puts("Buddy PASS masks=65535");
}
