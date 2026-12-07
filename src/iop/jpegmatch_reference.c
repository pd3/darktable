/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "common/colorspaces.h"
#include "common/exif.h"
#include "imageio/imageio_common.h"
#include "imageio/imageio_jpeg.h"
#include "imageio/imageio_libraw.h"
#include "iop/jpegmatch_fit.h"

static GBytes *_embedded_jpeg(const char *filename, GError **error)
{
#ifdef HAVE_LIBRAW
  // Prefer the same camera preview as the original LibRaw-based fitter.
  g_autoptr(GError) libraw_error = NULL;
  GBytes *preview = dt_imageio_libraw_extract_jpeg(filename, &libraw_error);
  if(preview) return preview;
#endif

  uint8_t *data = NULL;
  size_t size = 0;
  g_autofree char *mime = NULL;
  if(!dt_exif_get_thumbnail(filename, &data, &size, &mime)
     && !g_strcmp0(mime, "image/jpeg"))
    return g_bytes_new_take(data, size);
  free(data);

#ifdef HAVE_LIBRAW
  g_propagate_error(error, g_steal_pointer(&libraw_error));
#else
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                      _("Exif could not find an embedded JPEG and LibRaw support is disabled"));
#endif
  return NULL;
}

static gboolean _convert_to_srgb(uint8_t *pixels, const size_t count,
                                  uint8_t *icc, const int icc_size,
                                  const dt_colorspaces_color_profile_type_t type, GError **error)
{
  if(!icc_size && type != DT_COLORSPACE_ADOBERGB) return TRUE;

  const dt_colorspaces_color_profile_t *srgb
    = dt_colorspaces_get_profile(DT_COLORSPACE_SRGB, "", DT_PROFILE_DIRECTION_OUT);
  const dt_colorspaces_color_profile_t *adobe
    = dt_colorspaces_get_profile(DT_COLORSPACE_ADOBERGB, "", DT_PROFILE_DIRECTION_IN);
  cmsHPROFILE embedded = icc_size ? dt_colorspaces_get_rgb_profile_from_mem(icc, icc_size) : NULL;
  cmsHPROFILE input = icc_size ? embedded : adobe ? adobe->profile : NULL;
  cmsHTRANSFORM transform = input && srgb
    ? cmsCreateTransform(input, TYPE_RGBA_8, srgb->profile, TYPE_RGBA_8, INTENT_PERCEPTUAL, 0)
    : NULL;
  if(transform)
  {
    cmsDoTransform(transform, pixels, pixels, count);
    cmsDeleteTransform(transform);
  }
  dt_colorspaces_cleanup_profile(embedded);
  if(!transform)
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                        _("could not convert the embedded JPEG color profile to sRGB"));
  return transform != NULL;
}

guint8 *dt_jpegmatch_load_reference(const char *filename, int *width, int *height, GError **error)
{
  g_autoptr(GBytes) jpeg_data = _embedded_jpeg(filename, error);
  if(!jpeg_data) return NULL;

  gsize size = 0;
  const uint8_t *data = g_bytes_get_data(jpeg_data, &size);
  dt_imageio_jpeg_t jpeg = { 0 };
  // Keep enough detail for alignment while avoiding a full-size decode.
  if(dt_imageio_jpeg_decompress_header_scaled(data, size, &jpeg, 2560))
  {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                        _("could not read the embedded JPEG header"));
    return NULL;
  }

  const size_t count = (size_t)jpeg.width * jpeg.height;
  g_autofree uint8_t *pixels = g_try_malloc_n(count, 4);
  if(!pixels)
  {
    jpeg_destroy_decompress(&jpeg.dinfo);
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                _("could not allocate the %d × %d embedded JPEG"), jpeg.width, jpeg.height);
    return NULL;
  }

  const dt_image_orientation_t orientation = dt_imageio_jpeg_read_orientation(&jpeg);
  const dt_colorspaces_color_profile_type_t type = dt_imageio_jpeg_read_color_space(&jpeg);
  g_autofree uint8_t *icc = NULL;
  const int icc_size = dt_imageio_jpeg_copy_profile(&jpeg, &icc);
  if(dt_imageio_jpeg_decompress(&jpeg, pixels))
  {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                        _("could not decode the embedded JPEG pixels"));
    return NULL;
  }
  if(!_convert_to_srgb(pixels, count, icc, icc_size, type, error)) return NULL;

  const gboolean swap = orientation & ORIENTATION_SWAP_XY;
  *width = swap ? jpeg.height : jpeg.width;
  *height = swap ? jpeg.width : jpeg.height;
  if(orientation == ORIENTATION_NONE) return g_steal_pointer(&pixels);

  uint8_t *oriented = g_try_malloc_n(count, 4);
  if(!oriented)
  {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                        _("could not allocate the rotated JPEG preview"));
    return NULL;
  }
  dt_imageio_flip_buffers((char *)oriented, (const char *)pixels, 4,
                          jpeg.width, jpeg.height, *width, *height, jpeg.width * 4, orientation);
  return oriented;
}
