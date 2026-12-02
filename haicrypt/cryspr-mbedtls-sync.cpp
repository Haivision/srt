/*
 * SRT - Secure, Reliable, Transport
 * Copyright (c) 2026 Haivision Systems Inc.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 */

// C++ helper for cryspr-mbedtls.c. C99 has no portable mutex, so the
// SRT sync module is used to serialize access to the shared CTR-DRBG
// context, which mbedTLS does not protect unless built with
// MBEDTLS_THREADING_C.

#include <mbedtls/ctr_drbg.h>

#include "../srtcore/sync.h"

namespace
{
srt::sync::Mutex g_crysprMbedtls_drbg_lock;
}

extern "C" int crysprMbedtls_CtrDrbgRandomLocked(mbedtls_ctr_drbg_context* ctx, unsigned char* out, size_t len)
{
    srt::sync::ScopedLock lk(g_crysprMbedtls_drbg_lock);
    return mbedtls_ctr_drbg_random(ctx, out, len);
}
