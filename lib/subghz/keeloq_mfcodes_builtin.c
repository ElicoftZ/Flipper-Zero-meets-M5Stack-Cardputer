#include "keeloq_mfcodes_builtin.h"
#include <subghz_keystore.h>

/* KeeLoq manufacturer keys from the RocketGod SubGHz Toolkit key dump.
 *
 * The firmware only ever loads keeloq_mfcodes / keeloq_mfcodes_user from the
 * SD card, and the built-in one is an AES-256 keystore, so a board with no
 * card has no manufacturer keys at all and can never name a KeeLoq remote.
 * These are compiled in and seeded when the card files are missing, so the
 * same keys work with or without an SD card. */

typedef struct {
    uint64_t key;
    uint8_t type;
    const char* name;
} KeeLoqBuiltinKey;

static const KeeLoqBuiltinKey keeloq_builtin_keys[] = {
    {UINT64_C(0x8455F43584941223), 1, "DoorHan"},
    {UINT64_C(0xEEF3D4B2626C5578), 1, "Alligator"},
    {UINT64_C(0x0123456789ABCDEF), 2, "Stilmatic"},
    {UINT64_C(0xD5A5E7B2A7C1A0BA), 2, "Mongoose"},
    {UINT64_C(0x5504045708301203), 1, "SL_A6-A9/Tomahawk_9010"},
    {UINT64_C(0x4D41474E64796E65), 1, "Pantera"},
    {UINT64_C(0x9BF7F89BF8FE78DA), 1, "SL_A2-A4"},
    {UINT64_C(0xAAFBFBA8F7CFEDFC), 1, "Cenmax_St-5"},
    {UINT64_C(0xF6E5D4B32ABADCFE), 1, "SL_B6,B9_dop"},
    {UINT64_C(0x2587010764070864), 1, "Harpoon"},
    {UINT64_C(0x6408076407018725), 1, "Tomahawk_TZ-9030"},
    {UINT64_C(0x6F5E4D3B2AABCDEF), 1, "Tomahawk_Z,X_3-5"},
    {UINT64_C(0x66B446B980AC752B), 1, "Cenmax_St-7"},
    {UINT64_C(0x12332594A9189478), 1, "Sheriff"},
    {UINT64_C(0x4130850A82610A14), 1, "Pantera_CLK"},
    {UINT64_C(0x1234567890123456), 1, "Cenmax"},
    {UINT64_C(0x54365CB7676284F9), 1, "Alligator_S-275"},
    {UINT64_C(0x1961DAC2EB198847), 2, "Guard_RF-311A"},
    {UINT64_C(0xAD3C12A17028F11E), 1, "Partisan_RX"},
    {UINT64_C(0x68732C5056334728), 1, "APS-1100_APS-2550"},
    {UINT64_C(0x67732C5056334627), 1, "Pantera_XS/Jaguar"},
    {UINT64_C(0x54524D534543494E), 1, "NICE_Smilo"},
    {UINT64_C(0x484D6C6D73545253), 1, "NICE_MHOUSE"},
    {UINT64_C(0x08AEDAABAA981903), 1, "Dea_Mio"},
    {UINT64_C(0xFAAC05600002FAAC), 2, "Genius_Bravo"},
    {UINT64_C(0xFAAC05600001FAAC), 2, "FAAC_RC,XT"},
    {UINT64_C(0x53696C7669618C14), 5, "FAAC_SLH"},
    {UINT64_C(0x4C6D4D7A55644F76), 3, "BFT"},
    {UINT64_C(0x96638C36C99C2C9B), 1, "Came_Space"},
    {UINT64_C(0xFC4DE22CD5370320), 1, "DTM_Neo"},
    {UINT64_C(0xA9748532B7655297), 2, "GSN"},
    {UINT64_C(0xCEB6AE48B5C63ED2), 4, "Beninca"},
    {UINT64_C(0x9C61FD3A47B8E25C), 2, "Elmes_Poland"},
    {UINT64_C(0x0102030410203040), 1, "IronLogic"},
    {UINT64_C(0x4030201004030201), 1, "IL-100(Smart)"},
    {UINT64_C(0xF1A3E552C8647E55), 2, "Comunello"},
    {UINT64_C(0x7BCBEED4376EDCBF), 2, "Sommer(fsk476)"},
    {UINT64_C(0x9DA08153CF312BA7), 1, "Normstahl"},
    {UINT64_C(0x30317B307D794471), 1, "KEY"},
    {UINT64_C(0x89146E59537903B7), 1, "JCM_Tech"},
    {UINT64_C(0x314C3865304E3961), 1, "Novoferm"},
    {UINT64_C(0x8607427861394E30), 2, "EcoStar"},
    {UINT64_C(0x2626991902991902), 1, "Gibidi"},
    {UINT64_C(0x4772736565734769), 1, "Aprimatic"},
    {UINT64_C(0x414C455831393830), 1, "Kingates_Stylo4k"},
    {UINT64_C(0xBBEE9EDDAAF97ECC), 1, "Jolly_Motors"},
    {UINT64_C(0x188B0544A9B1DF14), 2, "Centurion"},
    {UINT64_C(0x4292903083134583), 2, "Monarch"},
    {UINT64_C(0x05AEDAABAA981903), 1, "Rosh"},
    {UINT64_C(0x352BABACA5F4DFE0), 1, "Pecinin"},
    {UINT64_C(0xFADA12FADA34F0DA), 1, "Rossi"},
    {UINT64_C(0x3E461AB4F76DA19B), 2, "Merlin"},
    {UINT64_C(0x572768229476CAFF), 2, "Motorline"},
    {UINT64_C(0xB3E5625A8CCD7139), 2, "Steelmate"},
    {UINT64_C(0x0000000023304758), 6, "KGB/Subaru"},
    {UINT64_C(0x0000000023304758), 7, "Magic_1"},
    {UINT64_C(0x0000000033205748), 7, "Magic_2"},
    {UINT64_C(0xAC35BB2759000000), 8, "Magic_3"},
    {UINT64_C(0x9804655AA5000000), 8, "Magic_4"},
    {UINT64_C(0xB51526E8F126D1D7), 0, "Teco"},
    {UINT64_C(0xAA38A7A32189B5A1), 0, "Mutanco_Mutancode"},
    {UINT64_C(0x1067DC33E7D88A46), 0, "Leopard"},
    {UINT64_C(0x8A326438B62287F5), 0, "Faraon"},
    {UINT64_C(0x6912FA557DC2418A), 0, "Reff"},
    {UINT64_C(0xB51A7AAB27351596), 0, "ZX-730-750-1055"},
};

size_t keeloq_mfcodes_builtin_count(void) {
    return COUNT_OF(keeloq_builtin_keys);
}

void keeloq_mfcodes_add_builtin(SubGhzKeystore* instance) {
    furi_check(instance);
    SubGhzKeyArray_t* data = subghz_keystore_get_data(instance);
    furi_check(data);

    for(size_t i = 0; i < COUNT_OF(keeloq_builtin_keys); ++i) {
        const KeeLoqBuiltinKey* src = &keeloq_builtin_keys[i];
        SubGhzKey entry = {
            .name = furi_string_alloc_set_str(src->name),
            .key = src->key,
            .type = src->type,
        };
        SubGhzKeyArray_push_back(*data, entry);
    }
}
