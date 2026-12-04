#pragma once

#include <stdint.h>
#include <stddef.h>
#include <furi_hal_rtc.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Generates detailed/random name based on configuration
 *
 * @param      name           buffer to write random name
 * @param      max_name_size  length of given buffer
 * @param[in]  prefix         The prefix of the name
 */
void name_generator_make_auto(char* name, size_t max_name_size, const char* prefix);
void name_generator_make_auto_datetime(
    char* name,
    size_t max_name_size,
    const char* prefix,
    DateTime* custom_time);

// Generate name without prefix in random names
void name_generator_make_auto_basic(char* name, size_t max_name_size, const char* prefix);

/** Selects the name used for suggested file names.
 *
 * Empty/NULL restores the built-in fixed list of 100 names. Set from the
 * Momentum settings (Device Name) so the user controls what their saves are
 * called instead of a random adjective/noun pair being invented each time.
 *
 * @param[in]  name  the name to use, or NULL/"" for the built-in list
 */
void name_generator_set_name(const char* name);

/** Gets the user-selected name.
 *
 * @return     the selected name, or NULL when the built-in list is in use
 */
const char* name_generator_get_name(void);

/** Gets the built-in name list (exactly 100 entries).
 *
 * @param[out] count  number of entries
 *
 * @return     pointer to the static name table
 */
const char* const* name_generator_get_names(size_t* count);

/** Generates random name
 *
 * @param      name           buffer to write random name
 * @param      max_name_size  length of given buffer
 * @param[in]  prefix         The prefix of the name
 */
void name_generator_make_random(char* name, size_t max_name_size);
void name_generator_make_random_prefixed(char* name, size_t max_name_size, const char* prefix);

/** Generates detailed name
 *
 * @param      name           buffer to write random name
 * @param      max_name_size  length of given buffer
 * @param[in]  prefix         The prefix of the name
 */
void name_generator_make_detailed(char* name, size_t max_name_size, const char* prefix);
void name_generator_make_detailed_datetime(
    char* name,
    size_t max_name_size,
    const char* prefix,
    DateTime* custom_time);

#ifdef __cplusplus
}
#endif
