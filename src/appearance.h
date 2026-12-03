#pragma once

#include <cstddef>

// Gives every ink annotation in the file `path` that has no appearance stream
// one, drawn by MuPDF, and saves the file as an incremental update (so
// signatures stay valid). Poppler writes ink annotations without one, and
// viewers such as Apple's Preview then show nothing.
// On failure, returns false with a message in `error`; the file is unchanged.
bool addInkAppearances(const char *path, const char *password, char *error, std::size_t errorSize);
