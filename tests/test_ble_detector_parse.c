#include "../applications/main/ble_detector/ble_detector_parse.h"
#include <assert.h>
#include <string.h>

int main(void) {
    DetectorMatch match;
    const uint8_t flipper[] = {3, 0x03, 0x80, 0x30};
    assert(ble_detector_parse(flipper, sizeof(flipper), &match));
    assert(match.kinds & DETECTOR_BIT(DetectorFlipper));
    const uint8_t name[] = {6, 0x09, 'h', 'c', '-', '0', '5'};
    assert(ble_detector_parse(name, sizeof(name), &match));
    assert(match.kinds & DETECTOR_BIT(DetectorSkimmer));
    assert(!strcmp(match.name, "hc-05"));
    const uint8_t truncated[] = {5, 0x09, 'a'};
    assert(!ble_detector_parse(truncated, sizeof(truncated), &match));
    const uint8_t odd_uuid[] = {2, 0x03, 0x80};
    assert(!ble_detector_parse(odd_uuid, sizeof(odd_uuid), &match));
    const uint8_t short_apple[] = {5, 0xff, 0x4c, 0x00, 0x07, 0x19};
    assert(!ble_detector_parse(short_apple, sizeof(short_apple), &match));
    assert(!ble_detector_parse(NULL, 0, &match));
    assert(!ble_detector_parse(flipper, sizeof(flipper), NULL));
    return 0;
}
