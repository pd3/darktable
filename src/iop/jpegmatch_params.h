/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "iop/jpegmatch_fit.h"

typedef enum dt_jpegmatch_export_t
{
  DT_JPEGMATCH_EXPORT_COMPACT = 0, // $DESCRIPTION: "compact (16-bit)"
  DT_JPEGMATCH_EXPORT_FULL = 1,    // $DESCRIPTION: "full precision (32-bit)"
  DT_JPEGMATCH_EXPORT_OMIT = 2,    // $DESCRIPTION: "omit JPEG match"
} dt_jpegmatch_export_t;

typedef struct dt_jpegmatch_params_v1_t
{
  int fitted;
  float grid[GRID_VALUES];
} dt_jpegmatch_params_v1_t;

// Version 2 is used only for the compact grid in embedded history.
typedef struct dt_jpegmatch_params_v2_t
{
  int fitted;
  float minimum;
  float maximum;
  uint16_t grid[GRID_VALUES];
} dt_jpegmatch_params_v2_t;

typedef struct dt_iop_jpegmatch_params_t
{
  int fitted;
  float grid[GRID_VALUES];
  dt_jpegmatch_export_t export_history; // $DEFAULT: DT_JPEGMATCH_EXPORT_COMPACT $DESCRIPTION: "embedded history"
} dt_iop_jpegmatch_params_t;

static inline void dt_jpegmatch_expand_grid(const dt_jpegmatch_params_v2_t *compact, float *grid)
{
  const double range = (double)compact->maximum - compact->minimum;
  for(int i = 0; i < GRID_VALUES; i++)
    grid[i] = compact->minimum + range * (compact->grid[i] / 65535.0);
}
