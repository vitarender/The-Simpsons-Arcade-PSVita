/*
 * First start from the owner's .ipa: unpacks Payload/simpsons3_iphone_en.app into
 * DATA_DIR so the port can read the bundle as plain files (ipa.c).
 */
#ifndef IPA_H
#define IPA_H

#include <stddef.h>
#include <stdint.h>

/* progress: `name` is the file being written (NULL at the end) */
typedef void (*ipa_progress_fn)(const char *name, uint64_t done, uint64_t total);

/* Looks for an .ipa holding Payload/simpsons3_iphone_en.app in DATA_DIR (then the ur0:
 * folder) and unpacks the bundle into `dest` (DATA_DIR "/simpsons3_iphone_en.app").
 * Returns 1 when unpacked, 0 when there is no such .ipa, -1 with `err` set. */
int ipa_unpack(const char *dest, ipa_progress_fn progress, char *err, size_t errlen);

#endif
