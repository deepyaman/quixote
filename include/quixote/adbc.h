/* SPDX-License-Identifier: Apache-2.0 */
/* Quixote ADBC 1.1 driver entry point. Link Quixote::adbc and pass
   QuixoteAdbcDriverInit to a driver manager, or load libquixote_adbc,
   which also exports the standard AdbcDriverInit name. */
#ifndef QUIXOTE_ADBC_H
#define QUIXOTE_ADBC_H

#include <arrow-adbc/adbc.h>

#include "quixote/export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fills an AdbcDriver for ADBC_VERSION_1_0_0 or ADBC_VERSION_1_1_0, writing
   only the bytes that version defines. Other versions return
   ADBC_STATUS_NOT_IMPLEMENTED. */
QUIXOTE_EXPORT AdbcStatusCode QuixoteAdbcDriverInit(int version, void* driver, struct AdbcError* error);

#ifdef __cplusplus
}
#endif

#endif /* QUIXOTE_ADBC_H */
