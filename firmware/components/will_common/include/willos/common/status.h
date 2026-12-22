#ifndef WILLOS_COMMON_STATUS_H
#define WILLOS_COMMON_STATUS_H

/* Local result codes. Wire encodings must explicitly define their own values.
 */
typedef enum {
    WILL_OK = 0,
    WILL_ERR_INVALID = 1,
    WILL_ERR_BUSY = 2,
    WILL_ERR_OFFLINE = 3,
    WILL_ERR_TIMEOUT = 4,
    WILL_ERR_REJECTED = 5,
    WILL_ERR_CANCELLED = 6,
    WILL_ERR_IO = 7,
    WILL_ERR_NOT_FOUND = 8,
    WILL_ERR_NO_SPACE = 9,
    WILL_ERR_STALE = 10,
    WILL_ERR_UNSUPPORTED = 11,
} will_status_t;

#endif
