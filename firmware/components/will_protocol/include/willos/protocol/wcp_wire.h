#ifndef WILL_WCP_WIRE_H
#define WILL_WCP_WIRE_H
#include "willos/protocol/version.h"
#include "willos/protocol/header.h"
#include "willos/protocol/message_id.h"

uint64_t will_wcp_read_le(const uint8_t *bytes, unsigned width);
void will_wcp_write_le(uint8_t *bytes, uint64_t value, unsigned width);
enum { WILL_WCP_SHORT = 0xd6, WILL_WCP_SHORT_HEADER = 12 };
/* Fixed P2P custody record, followed by CRC32 and one logical 4 KiB
 * page on TRANSFER, or new node and ownership serial on REDIRECT. */
enum { WILL_WCP_P2P_KEY_BYTES = 32, WILL_WCP_P2P_PAGE_BYTES = 4096,
       WILL_WCP_P2P_TRANSFER_BYTES = WILL_WCP_P2P_KEY_BYTES + 4 + WILL_WCP_P2P_PAGE_BYTES,
       WILL_WCP_P2P_REDIRECT_BYTES = WILL_WCP_P2P_KEY_BYTES + 5 };
/* Inspect routing metadata only; compact epochs require peer context.
 * Broadcast inspection returns dst=0 and its common header/payload length;
 * individual tags and recipient epochs are verified by WCP. */
bool will_wcp_inspect(const uint8_t *, size_t, will_wcp_header_t *, size_t *);
size_t will_wcp_compact(uint8_t *, size_t, const will_wcp_header_t *);
/* Canonical authenticated header for a negotiated compact frame. */
bool will_wcp_encode_compact_header(uint8_t *, size_t, const will_wcp_header_t *);
bool will_wcp_encode(uint8_t *out, size_t size, const will_wcp_header_t *h);
bool will_wcp_decode(const uint8_t *in, size_t size, will_wcp_header_t *h);
#endif
