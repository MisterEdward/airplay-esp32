#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Write a binary plist as an indented, sanitized text tree for diagnostics.
 * Data values are reduced to their length, strings are shortened, and string
 * or integer values under identifying or secret keys (seed, token, UUID,
 * device ID, MAC address, secret, password) are replaced by "<redacted>".
 * Malformed input stops the walk with an "!" line; nesting and the number of
 * visited objects are bounded.  Returns the number of characters written
 * (always NUL-terminated when cap > 0); output that does not fit ends with
 * "...\n".
 */
size_t bplist_dump_sanitized(const uint8_t *plist, size_t len, char *out,
                             size_t cap);
