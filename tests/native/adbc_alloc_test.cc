// SPDX-License-Identifier: Apache-2.0
// Allocation failures inside ADBC calls become status codes; nothing escapes the C ABI.
#include <cstring>
#include <iostream>

#include "failing_new.h"
#include "quixote/adbc.h"

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::cerr << __FILE__ << ":" << __LINE__ << ": check failed: " #cond "\n"; \
      return 1;                                                                  \
    }                                                                            \
  } while (0)

namespace {
void Clear(AdbcError* error) {
  if (error->release) error->release(error);
  *error = ADBC_ERROR_INIT;
}
}  // namespace

int main() {
  AdbcDriver driver;
  std::memset(&driver, 0, sizeof(driver));
  AdbcError error = ADBC_ERROR_INIT;
  CHECK(QuixoteAdbcDriverInit(ADBC_VERSION_1_1_0, &driver, &error) == ADBC_STATUS_OK);

  AdbcDatabase db{};
  CHECK(driver.DatabaseNew(&db, &error) == ADBC_STATUS_OK);
  for (int n = 0; n < 8; ++n) {
    FailNewAfter(n);
    const auto text = driver.DatabaseSetOption(&db, "quixote.cpu_threads", "2", &error);
    FailNewAfter(-1);
    CHECK(text == ADBC_STATUS_OK || text == ADBC_STATUS_INTERNAL);
    Clear(&error);
    FailNewAfter(n);
    const auto number = driver.DatabaseSetOptionInt(&db, "quixote.io_threads", 2, &error);
    FailNewAfter(-1);
    CHECK(number == ADBC_STATUS_OK || number == ADBC_STATUS_INTERNAL);
    Clear(&error);
  }
  CHECK(driver.DatabaseInit(&db, &error) == ADBC_STATUS_OK);
  AdbcConnection conn{};
  CHECK(driver.ConnectionNew(&conn, &error) == ADBC_STATUS_OK);
  CHECK(driver.ConnectionInit(&conn, &db, &error) == ADBC_STATUS_OK);

  // A metadata stream that fails to build leaves the caller's output untouched.
  bool succeeded = false;
  for (int n = 0; n < 400 && !succeeded; ++n) {
    ArrowArrayStream out{};
    FailNewAfter(n);
    const auto status = driver.ConnectionGetInfo(&conn, nullptr, 0, &out, &error);
    FailNewAfter(-1);
    if (status == ADBC_STATUS_OK) {
      CHECK(out.release != nullptr);
      out.release(&out);
      succeeded = true;
    } else {
      CHECK(status == ADBC_STATUS_INTERNAL && out.release == nullptr);
    }
    Clear(&error);
  }
  CHECK(succeeded);

  CHECK(driver.ConnectionRelease(&conn, &error) == ADBC_STATUS_OK);
  CHECK(driver.DatabaseRelease(&db, &error) == ADBC_STATUS_OK);
  std::cout << "adbc_alloc_test passed\n";
  return 0;
}
