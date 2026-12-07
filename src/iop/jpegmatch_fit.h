/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <gio/gio.h>
#include <stdint.h>

#define GRID_EDGE 17
#define GRID_VALUES (3 * GRID_EDGE * GRID_EDGE * GRID_EDGE)

G_BEGIN_DECLS

// Reference is packed, oriented sRGB RGBX. Preview is packed sRGB float RGB.
guint8 *dt_jpegmatch_load_reference(const char *filename, int *width, int *height, GError **error);
gboolean dt_jpegmatch_fit(const float *preview, int width, int height,
                          const uint8_t *reference, int reference_width, int reference_height,
                          GCancellable *cancel, float *grid, GError **error);

G_END_DECLS
