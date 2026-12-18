#pragma once

#include "verify/verify.h"

/*
 * PRODUCTION trusted signing keys (public halves only).
 *
 * Empty for now: a build with no keys rejects every manifest, which is the
 * safe default. Dev builds use the generated, gitignored verify_keys_dev.h
 * instead (run tools/gen_dev_keys.py). Real keys are added here at the
 * hardening stage: one "current" and one "next" key, to allow rotation.
 */
static const verify_key_t g_trusted_keys[] = {
    { NULL, NULL },
};

