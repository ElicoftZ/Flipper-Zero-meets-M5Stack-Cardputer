#include "version.h"
#include <stdlib.h>
#include <string.h>

struct Version {
    const char* git_hash;
    const char* git_branch;
    const char* git_branch_num;
    const char* build_date;
    const char* version;
    const char* custom_name;
    const char* firmware_origin;
    const char* git_origin;
    uint8_t target;
    bool dirty_flag;
};

static Version firmware_version = {
    .git_hash = "Elicoftz",
    .git_branch = "Elicoftz v2",
    .git_branch_num = "0",
    .build_date = __DATE__,
    .version = "2.0-beta.4",
    .custom_name = "Elicoftz",
    .firmware_origin = "Elicoftz",
    .git_origin = "local",
    .target = 32,
    .dirty_flag = false,
};

const Version* version_get(void) {
    return &firmware_version;
}

const char* version_get_githash(const Version* v) {
    if(!v) v = version_get();
    return v->git_hash;
}

const char* version_get_gitbranch(const Version* v) {
    if(!v) v = version_get();
    return v->git_branch;
}

const char* version_get_gitbranchnum(const Version* v) {
    if(!v) v = version_get();
    return v->git_branch_num;
}

const char* version_get_builddate(const Version* v) {
    if(!v) v = version_get();
    return v->build_date;
}

const char* version_get_version(const Version* v) {
    if(!v) v = version_get();
    return v->version;
}

const char* version_get_custom_name(const Version* v) {
    if(!v) v = version_get();
    return v->custom_name;
}

void version_set_custom_name(Version* v, const char* name) {
    if(!v) return;
    v->custom_name = name;
}

uint8_t version_get_target(const Version* v) {
    if(!v) v = version_get();
    return v->target;
}

bool version_get_dirty_flag(const Version* v) {
    if(!v) v = version_get();
    return v->dirty_flag;
}

const char* version_get_firmware_origin(const Version* v) {
    if(!v) v = version_get();
    return v->firmware_origin;
}

const char* version_get_git_origin(const Version* v) {
    if(!v) v = version_get();
    return v->git_origin;
}
