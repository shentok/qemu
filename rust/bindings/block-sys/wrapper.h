/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Local experiment, not for upstream submission. */

/*
 * This header file is meant to be used as input to the `bindgen` application
 * in order to generate C FFI compatible Rust bindings.
 */

/*
 * We block include/qemu/typedefs.h from bindgen, add here symbols
 * that are needed as opaque types by other functions.
 */
typedef struct BlockBackend BlockBackend;
typedef struct BlockBackendRootState BlockBackendRootState;
typedef struct BlockDriverState BlockDriverState;

#include "qemu/osdep.h"

#include "block/block-common.h"
#include "system/block-backend-common.h"
#include "system/block-backend-global-state.h"
#include "system/block-backend-io.h"
