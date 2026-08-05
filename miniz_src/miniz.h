// Minimal umbrella header -- only pulls in the pieces miniz_tinfl.c
// actually needs (common types + the inflate-only API). We deliberately
// skip miniz_tdef.h (compression) and miniz_zip.h (zip archive format) --
// CAR files only need raw DEFLATE/zlib decompression, not either of those.
#pragma once
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ARCHIVE_WRITING_APIS
#define MINIZ_NO_TIME
#include "miniz_common.h"
#include "miniz_tinfl.h"

