#ifndef WILLOS_WDSM_CERTIFICATE_INTERNAL_H
#define WILLOS_WDSM_CERTIFICATE_INTERNAL_H

#include "willos/wdsm/certificate.h"

/* Only change the extent after detach. Keep the boot-wide generation counter.
 */
will_status_t wdsm_bind_extent(will_wdsm_owner_t *owner,
                               const will_wdsm_stamp_t *stamp, uint32_t size);

#endif
