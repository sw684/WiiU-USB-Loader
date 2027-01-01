// Finds games by name.
#pragma once

#include <stddef.h>

// Lower case letters, digits and single spaces only: accents, apostrophes and dots go, other signs become spaces.
void searchPlain(const char *name, char *out, size_t size);

// How well a name matches what was typed, both as searchPlain gives them: 0 the name starts with it, 1 words in it do,
// 2 it's somewhere inside words, -1 not at all.
int searchRank(const char *name, const char *typed);
