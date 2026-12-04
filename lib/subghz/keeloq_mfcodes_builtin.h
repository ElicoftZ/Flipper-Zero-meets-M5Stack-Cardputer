#pragma once

#include <subghz_keystore.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Appends the compiled-in KeeLoq manufacturer keys to a keystore.
 *
 * Seeds keys that otherwise only exist on the SD card, so KeeLoq decoding can
 * still name a remote on a board with no card inserted.
 *
 * @param      instance  the keystore to seed
 */
void keeloq_mfcodes_add_builtin(SubGhzKeystore* instance);

/** Number of compiled-in manufacturer keys. */
size_t keeloq_mfcodes_builtin_count(void);

#ifdef __cplusplus
}
#endif
