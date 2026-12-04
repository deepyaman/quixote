// SPDX-License-Identifier: MIT
#include "quixote/c_abi.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

int fixture_make_stream(struct ArrowArrayStream*, int);
int fixture_make_table(struct ArrowArrayStream*, int);
void fixture_close_runtime(void);
void fixture_fail_allocations(int);
int fixture_failed_allocations(void);
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

static int64_t value(const struct ArrowArray* root, int column, int row) {
  const struct ArrowArray* child = root->children[column];
  int64_t out;
  memcpy(&out, (const unsigned char*)child->buffers[1] + (child->offset + root->offset + row) * 8, 8);
  return out;
}
int main(void) {
  for (int bad = 0; bad < 2; ++bad) {
    struct ArrowArrayStream stream = {0};
    struct ArrowSchema schema = {0};
    struct ArrowArray first = {0}, second = {0}, end = {0};
    REQUIRE(fixture_make_stream(&stream, bad) == 0);
    REQUIRE(stream.get_schema(&stream, &schema) == 0);
    REQUIRE(strcmp(schema.format, "+s") == 0 && schema.n_children == 2);
    REQUIRE(strcmp(schema.children[0]->format, "l") == 0);
    REQUIRE(stream.get_next(&stream, &first) == 0 && first.release);
    REQUIRE(first.length == 2 && value(&first, 0, 0) == 22);
    if (bad) {
      REQUIRE(stream.get_next(&stream, &second) == EINVAL && !second.release);
      const char* message = stream.get_last_error(&stream);
      REQUIRE(message && strstr(message, "Arrow array"));
      REQUIRE(stream.get_next(&stream, &end) == EINVAL && !end.release);
    } else {
      REQUIRE(stream.get_next(&stream, &second) == 0 && second.release);
      REQUIRE(stream.get_next(&stream, &end) == 0 && !end.release);
      second.release(&second);
    }
    stream.release(&stream);
    fixture_close_runtime();
    REQUIRE(value(&first, 0, 0) == 22);
    const struct ArrowArray* child = first.children[0];
    REQUIRE((((const unsigned char*)child->buffers[0])[(child->offset + 1) / 8] &
             (1U << ((child->offset + 1) % 8))) == 0);
    REQUIRE(strcmp(schema.children[0]->name, "x") == 0);
    first.release(&first); schema.release(&schema);
    REQUIRE(!first.release && !schema.release && !stream.release);
  }
  // No C++ allocation is possible while the callback copies a pre-existing error.
  struct ArrowArrayStream failed = {0}; struct ArrowArray out = {0};
  REQUIRE(fixture_make_stream(&failed, 2) == 0);
  fixture_fail_allocations(1);
  const int code = failed.get_next(&failed, &out);
  fixture_fail_allocations(0);
  REQUIRE(code == EIO && !out.release);
  REQUIRE(fixture_failed_allocations() > 0);
  REQUIRE(strstr(failed.get_last_error(&failed), "diagnostic allocation failed"));
  failed.release(&failed); fixture_close_runtime();

  for (int empty = 0; empty < 2; ++empty) {
    struct ArrowArrayStream stream = {0}; struct ArrowArray a = {0}, b = {0}, end = {0};
    REQUIRE(fixture_make_table(&stream, empty) == 0);
    if (!empty) {
      REQUIRE(stream.get_next(&stream, &a) == 0 && a.release);
      REQUIRE(stream.get_next(&stream, &b) == 0 && b.release);
    }
    REQUIRE(stream.get_next(&stream, &end) == 0 && !end.release);
    stream.release(&stream);
    if (!empty) {
      REQUIRE(value(&a, 0, 0) == 7 && value(&b, 0, 1) == 19);
      a.release(&a); b.release(&b);
    }
  }
  return 0;
}
