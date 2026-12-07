/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "bauhaus/bauhaus.h"
#include "common/darktable.h"
#include "common/image.h"
#include "common/imagebuf.h"
#include "common/iop_profile.h"
#include "control/control.h"
#include "control/jobs.h"
#include "control/signal.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/imageop_math.h"

#include "gui/gtk.h"
#include "iop/jpegmatch_params.h"

DT_MODULE_INTROSPECTION(3, dt_iop_jpegmatch_params_t)

typedef struct dt_jpegmatch_global_t
{
  dt_iop_order_iccprofile_info_t *srgb;
  dt_iop_order_iccprofile_info_t *linear_rgb;
} dt_jpegmatch_global_t;

typedef struct dt_jpegmatch_request_t dt_jpegmatch_request_t;

typedef struct dt_jpegmatch_gui_t
{
  gint refs;
  dt_iop_module_t *module;
  GtkWidget *label;
  GtkWidget *retry;
  GtkWidget *export_history;
  dt_imgid_t failed_image;
  dt_jpegmatch_request_t *request;
} dt_jpegmatch_gui_t;

struct dt_jpegmatch_request_t
{
  dt_jpegmatch_gui_t *gui;
  dt_imgid_t imgid;
  int width;
  int height;
  float *preview;
  float grid[GRID_VALUES];
  char filename[PATH_MAX];
  GCancellable *cancel;
  GError *error;
  gboolean started;
  gboolean fitted;
};

const char *name()
{
  return _("JPEG match");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self, _("match a RAW to its embedded camera JPEG"),
                                _("corrective"),
                                _("linear, RGB, display-referred"),
                                _("sRGB"),
                                _("linear, RGB, display-referred"));
}

int default_group()
{
  return IOP_GROUP_GRADING | IOP_GROUP_COLOR;
}

int flags()
{
  return IOP_FLAGS_ONE_INSTANCE | IOP_FLAGS_UNSAFE_COPY;
}

static dt_iop_order_iccprofile_info_t *_new_builtin_profile(const dt_colorspaces_color_profile_type_t type)
{
  const dt_colorspaces_color_profile_t *profile =
    dt_colorspaces_get_profile(type, "", DT_PROFILE_DIRECTION_ANY);
  return profile ? dt_ioppr_new_profile_info(type, "", profile->profile, INTENT_PERCEPTUAL) : NULL;
}

void init_global(dt_iop_module_so_t *self)
{
  dt_jpegmatch_global_t *profiles = g_new0(dt_jpegmatch_global_t, 1);
  profiles->srgb = _new_builtin_profile(DT_COLORSPACE_SRGB);
  profiles->linear_rgb = _new_builtin_profile(DT_COLORSPACE_LIN_REC709);
  self->data = profiles;
}

void cleanup_global(dt_iop_module_so_t *self)
{
  dt_jpegmatch_global_t *profiles = self->data;
  dt_ioppr_free_profile_info(profiles->srgb);
  dt_ioppr_free_profile_info(profiles->linear_rgb);
  g_free(profiles);
  self->data = NULL;
}

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  if(old_version != 1 && old_version != 2) return 1;

  dt_iop_jpegmatch_params_t *params = calloc(1, sizeof(*params));
  if(old_version == 1)
  {
    const dt_jpegmatch_params_v1_t *old = old_params;
    params->fitted = old->fitted;
    memcpy(params->grid, old->grid, sizeof(params->grid));
  }
  else
  {
    const dt_jpegmatch_params_v2_t *old = old_params;
    params->fitted = old->fitted;
    dt_jpegmatch_expand_grid(old, params->grid);
  }
  params->export_history = DT_JPEGMATCH_EXPORT_COMPACT;
  *new_params = params;
  *new_params_size = sizeof(*params);
  *new_version = 3;
  return 0;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

static void _gui_unref(dt_jpegmatch_gui_t *gui)
{
  if(g_atomic_int_dec_and_test(&gui->refs))
    g_free(gui);
}

static void _request_free(dt_jpegmatch_request_t *request)
{
  g_free(request->preview);
  g_clear_object(&request->cancel);
  g_clear_error(&request->error);
  _gui_unref(request->gui);
  g_free(request);
}

static void _cancel_fit(dt_jpegmatch_request_t *request)
{
  g_cancellable_cancel(request->cancel);
}

// Only the GTK main thread reads or changes the live module and its history.
static gboolean _is_current(const dt_jpegmatch_request_t *request)
{
  const dt_iop_module_t *self = request->gui->module;
  return !g_cancellable_is_cancelled(request->cancel) && self && self->dev->image_storage.id == request->imgid && self->enabled
    && !((const dt_iop_jpegmatch_params_t *)self->params)->fitted;
}

static void _finish(dt_jpegmatch_request_t *request, const float *grid, const char *error)
{
  dt_jpegmatch_gui_t *gui = request->gui;
  dt_iop_module_t *self = gui->module;
  const gboolean current = _is_current(request);
  if(self)
  {
    dt_iop_gui_enter_critical_section(self);
    if(gui->request == request) gui->request = NULL;
    if(current && error) gui->failed_image = request->imgid;
    dt_iop_gui_leave_critical_section(self);
  }

  if(current && grid)
  {
    dt_iop_jpegmatch_params_t *params = self->params;
    memcpy(params->grid, grid, sizeof(params->grid));
    params->fitted = 1;
    gtk_label_set_text(GTK_LABEL(gui->label), _("matched to the camera JPEG"));
    dt_dev_add_history_item(self->dev, self, TRUE);
  }
  else if(current && error)
  {
    g_autofree char *message = g_strdup_printf("%s\n\n%s",
                                               _("could not match the camera JPEG"), error);
    gtk_label_set_text(GTK_LABEL(gui->label), message);
    gtk_widget_show(gui->retry);
    dt_control_log(_("JPEG match failed. See the module for details."));
    dt_print(DT_DEBUG_ALWAYS, "[jpegmatch] image %d, RAW preview %d × %d: %s\n",
             request->imgid, request->width, request->height, error);
  }
  else if(self && self->enabled)
  {
    // Switching images during a fit can leave the new preview cached.
    dt_dev_reprocess_preview(self->dev, self->iop_order);
  }
  _request_free(request);
}

static gboolean _fit_done(gpointer user_data)
{
  dt_jpegmatch_request_t *request = user_data;
  _finish(request, request->fitted ? request->grid : NULL,
           request->error ? request->error->message : NULL);
  return G_SOURCE_REMOVE;
}

static int32_t _fit_job(dt_job_t *job)
{
  dt_jpegmatch_request_t *request = dt_control_job_get_params(job);
  if(g_cancellable_set_error_if_cancelled(request->cancel, &request->error)) return 1;

  dt_control_job_set_progress(job, 0.1);
  int width = 0, height = 0;
  g_autofree uint8_t *reference =
    dt_jpegmatch_load_reference(request->filename, &width, &height, &request->error);
  if(!reference)
  {
    g_prefix_error(&request->error, "%s ", _("Reading the camera JPEG failed."));
    return 1;
  }
  dt_print(DT_DEBUG_IMAGEIO, "[jpegmatch] image %d: aligning RAW %d × %d with JPEG %d × %d\n",
           request->imgid, request->width, request->height, width, height);
  dt_control_job_set_progress(job, 0.25);
  request->fitted = dt_jpegmatch_fit(request->preview, request->width, request->height,
                                     reference, width, height, request->cancel,
                                     request->grid, &request->error);
  if(request->fitted) dt_control_job_set_progress(job, 1.0);
  return request->fitted ? 0 : 1;
}

static void _queue_fit_result(void *data)
{
  dt_jpegmatch_request_t *request = data;
  g_clear_pointer(&request->preview, g_free);
  if(!request->fitted && !request->error)
    g_set_error_literal(&request->error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        _("the fitting job ended before it could process the previews"));
  g_idle_add(_fit_done, request);
}

static gboolean _start_fit(gpointer user_data)
{
  dt_jpegmatch_request_t *request = user_data;
  if(!_is_current(request) || request->error)
    return _fit_done(request);

  gboolean from_cache = TRUE;
  dt_image_full_path(request->imgid, request->filename, sizeof(request->filename), &from_cache);
  if(!request->filename[0])
  {
    _finish(request, NULL, _("could not locate the RAW file for this edit"));
    return G_SOURCE_REMOVE;
  }

  dt_job_t *job = dt_control_job_create(_fit_job, "%s", _("matching the camera JPEG"));
  if(!job)
  {
    _finish(request, NULL, _("could not create the JPEG fitting job"));
    return G_SOURCE_REMOVE;
  }
  request->started = TRUE;
  gtk_label_set_text(GTK_LABEL(request->gui->label), _("matching the camera JPEG…"));
  dt_control_job_set_params(job, request, _queue_fit_result);
  dt_control_job_add_progress(job, _("matching the camera JPEG"), FALSE);
  dt_control_add_job(DT_JOB_QUEUE_USER_BG, job);
  return G_SOURCE_REMOVE;
}

static dt_jpegmatch_request_t *_capture_request(dt_iop_module_t *self,
                                               const dt_dev_pixelpipe_t *pipe,
                                               const dt_iop_roi_t *roi)
{
  if(!self->dev->gui_attached || !(pipe->type & DT_DEV_PIXELPIPE_PREVIEW)
     || !dt_image_is_raw(&pipe->image))
    return NULL;

  dt_jpegmatch_request_t *request = NULL;
  dt_iop_gui_enter_critical_section(self);
  dt_jpegmatch_gui_t *gui = (dt_jpegmatch_gui_t *)self->gui_data;
  if(gui && !gui->request && gui->failed_image != pipe->image.id)
  {
    request = g_new0(dt_jpegmatch_request_t, 1);
    request->gui = gui;
    g_atomic_int_inc(&gui->refs);
    request->imgid = pipe->image.id;
    request->width = roi->width;
    request->height = roi->height;
    request->cancel = g_cancellable_new();
    gui->request = request;
  }
  dt_iop_gui_leave_critical_section(self);
  return request;
}

static inline float _unit(const float value)
{
  return fminf(1.0f, fmaxf(0.0f, value));
}

static void _apply_grid(float *pixels, const size_t count, const float *grid,
                        const dt_iop_order_iccprofile_info_t *srgb)
{
  DT_OMP_FOR()
  for(size_t index = 0; index < count; index++)
  {
    float *pixel = pixels + 4 * index;
    dt_aligned_pixel_t bounded, encoded, matched;
    for(int channel = 0; channel < 3; channel++)
      bounded[channel] = _unit(pixel[channel]);
    bounded[3] = pixel[3];
    dt_ioppr_encode_rgb(bounded, encoded, srgb);

    int lower[3];
    float fraction[3];
    for(int channel = 0; channel < 3; channel++)
    {
      const float coordinate = _unit(encoded[channel]) * (GRID_EDGE - 1);
      lower[channel] = MIN((int)coordinate, GRID_EDGE - 2);
      fraction[channel] = coordinate - lower[channel];
    }

    float rgb[3] = { 0.0f };
    for(int b = 0; b < 2; b++)
      for(int g = 0; g < 2; g++)
        for(int r = 0; r < 2; r++)
        {
          const int node = lower[0] + r
            + GRID_EDGE * (lower[1] + g + GRID_EDGE * (lower[2] + b));
          const float weight = (r ? fraction[0] : 1.0f - fraction[0])
            * (g ? fraction[1] : 1.0f - fraction[1])
            * (b ? fraction[2] : 1.0f - fraction[2]);
          for(int channel = 0; channel < 3; channel++)
            rgb[channel] += weight * grid[3 * node + channel];
        }
    for(int channel = 0; channel < 3; channel++)
      encoded[channel] = _unit(rgb[channel]);
    dt_ioppr_decode_rgb(encoded, matched, srgb);
    // Sample the JPEG LUT within its domain and carry the excess in linear light.
    for(int channel = 0; channel < 3; channel++)
      pixel[channel] = matched[channel] + (pixel[channel] - bounded[channel]);
  }
}

void process(dt_iop_module_t *self, dt_dev_pixelpipe_iop_t *piece,
             const void *const input, void *const output,
             const dt_iop_roi_t *const roi_in, const dt_iop_roi_t *const roi_out)
{
  const dt_iop_jpegmatch_params_t *params = piece->data;
  if(!dt_iop_have_required_input_format(4, self, piece->colors, input, output, roi_in, roi_out))
    return;

  const int width = roi_in->width;
  const int height = roi_in->height;
  const size_t count = (size_t)width * height;
  dt_jpegmatch_request_t *request = params->fitted ? NULL : _capture_request(self, piece->pipe, roi_in);
  if(!params->fitted && !request)
  {
    dt_iop_image_copy_by_size(output, input, width, height, 4);
    return;
  }

  const dt_iop_order_iccprofile_info_t *work =
    dt_ioppr_get_pipe_current_profile_info(self, piece->pipe);
  const dt_jpegmatch_global_t *profiles = self->global_data;
  const dt_iop_order_iccprofile_info_t *srgb = profiles->srgb;
  const dt_iop_order_iccprofile_info_t *lut_space =
    params->fitted ? profiles->linear_rgb : srgb;
  if(!work || !srgb || !lut_space)
  {
    if(request)
    {
      g_set_error_literal(&request->error, G_IO_ERROR, G_IO_ERROR_FAILED,
                          _("could not prepare the color profiles for JPEG match"));
      g_idle_add(_start_fit, request);
    }
    dt_iop_image_copy_by_size(output, input, width, height, 4);
    return;
  }

  if(params->fitted)
  {
    dt_ioppr_transform_image_colorspace_rgb(input, output, width, height,
                                            work, lut_space, "JPEG match input");
    _apply_grid(output, count, params->grid, srgb);
    dt_ioppr_transform_image_colorspace_rgb(output, output, width, height,
                                            lut_space, work, "JPEG match output");
    return;
  }

  dt_ioppr_transform_image_colorspace_rgb(input, output, width, height,
                                          work, srgb, "JPEG match preview");
  request->preview = g_try_new(float, count * 3);
  if(request->preview)
  {
    const float *rgba = output;
    for(size_t i = 0; i < count; i++)
      memcpy(request->preview + 3 * i, rgba + 4 * i, 3 * sizeof(float));
  }
  else
  {
    g_set_error_literal(&request->error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                        _("could not allocate the RAW fitting preview"));
  }
  g_idle_add(_start_fit, request);
  dt_iop_image_copy_by_size(output, input, width, height, 4);
}

static void _retry(GtkButton *button, gpointer user_data)
{
  dt_iop_module_t *self = user_data;
  dt_jpegmatch_gui_t *gui = (dt_jpegmatch_gui_t *)self->gui_data;
  dt_iop_gui_enter_critical_section(self);
  gui->failed_image = 0;
  dt_iop_gui_leave_critical_section(self);
  gtk_widget_hide(gui->retry);
  dt_dev_reprocess_preview(self->dev, self->iop_order);
}

static void _export_history_changed(GtkWidget *widget, dt_iop_module_t *self)
{
  if(darktable.gui->reset) return;
  dt_iop_jpegmatch_params_t *params = self->params;
  const int setting = dt_bauhaus_combobox_get(widget);
  if(setting < 0 || params->export_history == (dt_jpegmatch_export_t)setting) return;
  params->export_history = setting;
  dt_dev_add_history_item_target(self->dev, self, FALSE, widget);
}

void gui_update(dt_iop_module_t *self)
{
  dt_jpegmatch_gui_t *gui = (dt_jpegmatch_gui_t *)self->gui_data;
  const dt_iop_jpegmatch_params_t *params = self->params;
  dt_bauhaus_combobox_set_from_value(gui->export_history, params->export_history);
  const dt_imgid_t imgid = self->dev->image_storage.id;
  dt_iop_gui_enter_critical_section(self);
  if(gui->request && (!self->enabled || gui->request->imgid != imgid)) _cancel_fit(gui->request);
  if(!self->enabled || gui->failed_image != imgid) gui->failed_image = 0;
  const gboolean failed = gui->failed_image == imgid && !params->fitted;
  const gboolean fitting = gui->request && !g_cancellable_is_cancelled(gui->request->cancel)
    && gui->request->started;
  dt_iop_gui_leave_critical_section(self);
  if(failed) return;
  gtk_widget_hide(gui->retry);
  gtk_label_set_text(GTK_LABEL(gui->label),
                     params->fitted ? _("matched to the camera JPEG")
                     : fitting ? _("matching the camera JPEG…")
                     : dt_image_is_raw(&self->dev->image_storage)
                       ? _("enable to match the camera JPEG")
                       : _("requires a RAW with an embedded JPEG"));
}

static void _history_changed(gpointer instance, dt_iop_module_t *self)
{
  if(!self->enabled) gui_update(self);
}

void gui_reset(dt_iop_module_t *self)
{
  dt_jpegmatch_gui_t *gui = (dt_jpegmatch_gui_t *)self->gui_data;
  dt_iop_gui_enter_critical_section(self);
  if(gui->request) _cancel_fit(gui->request);
  gui->failed_image = 0;
  dt_iop_gui_leave_critical_section(self);
}

void gui_init(dt_iop_module_t *self)
{
  dt_jpegmatch_gui_t *gui = g_new0(dt_jpegmatch_gui_t, 1);
  gui->refs = 1;
  gui->module = self;
  self->gui_data = (dt_iop_gui_data_t *)gui;
  self->widget = dt_gui_vbox();
  gui->label = gtk_label_new(_("enable to match the camera JPEG"));
  gtk_label_set_line_wrap(GTK_LABEL(gui->label), TRUE);
  gtk_label_set_line_wrap_mode(GTK_LABEL(gui->label), PANGO_WRAP_WORD_CHAR);
  dt_gui_box_add(self->widget, gui->label);
  gui->retry = gtk_button_new_with_label(_("retry"));
  gtk_widget_set_no_show_all(gui->retry, TRUE);
  dt_gui_box_add(self->widget, gui->retry);
  g_signal_connect(gui->retry, "clicked", G_CALLBACK(_retry), self);
  gui->export_history = dt_bauhaus_combobox_new(self);
  dt_action_t *action = dt_bauhaus_widget_set_label(gui->export_history, NULL, N_("embedded history"));
  dt_introspection_field_t *field = self->so->get_f("export_history");
  dt_bauhaus_combobox_add_introspection(gui->export_history, action, field->Enum.values,
                                        DT_JPEGMATCH_EXPORT_COMPACT, DT_JPEGMATCH_EXPORT_OMIT);
  dt_bauhaus_combobox_set_default(gui->export_history, DT_JPEGMATCH_EXPORT_COMPACT);
  dt_gui_box_add(self->widget, gui->export_history);
  g_signal_connect(gui->export_history, "value-changed", G_CALLBACK(_export_history_changed), self);
  gtk_widget_set_tooltip_text(gui->export_history,
                             _("Size of the JPEG match fit when develop history is embedded in an export. "
                               "Compact reduces the precision of the embedded grid. "
                               "All options use the original fit for rendered pixels and the RAW sidecar."));
  DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_DEVELOP_HISTORY_CHANGE, _history_changed);
}

void gui_cleanup(dt_iop_module_t *self)
{
  DT_CONTROL_SIGNAL_DISCONNECT(_history_changed, self);
  dt_iop_gui_enter_critical_section(self);
  dt_jpegmatch_gui_t *gui = (dt_jpegmatch_gui_t *)self->gui_data;
  self->gui_data = NULL;
  gui->module = NULL;
  if(gui->request) _cancel_fit(gui->request);
  dt_iop_gui_leave_critical_section(self);
  _gui_unref(gui);
}
