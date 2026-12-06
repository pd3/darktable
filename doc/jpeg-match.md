# JPEG match

JPEG match is an experimental darkroom processing module for RAW files with a
camera JPEG embedded in the RAW. Open the photo in darkroom, search for
**JPEG match**, and switch it on. The first fit runs in the background. After
the match completes, use the module's power switch to compare the two looks.
The same fit is reused for the full-resolution export and after the edit is
reopened.

The module matches the color and tone from the darkroom preview at the first
activation. It accounts for the enabled processing up to JPEG match, including
the tone mapper. The match stays fixed as you edit exposure, white balance, and
other upstream settings. Reset JPEG match to fit the new
preview. The result is a global color transform, and the camera's local contrast
and sharpening are outside the scope of the fit.

Ordinary history copy skips JPEG match because its fit belongs to the source
photo. An explicit full or selective history copy can still include the fit.

The fitting job runs in darktable and uses its RAW preview, LibRaw and Exiv2
preview readers, JPEG decoder, orientation handling, and color profiles.
Large embedded JPEGs are downsampled during decode to limit fitting memory.
OpenCV aligns the previews and Eigen solves the color fit. The fitted 17³ RGB
grid lives in darktable's regular edit history and in the regular XMP sidecar
if sidecar writing is enabled. No separate LUT, intermediate image, or match
directory is generated.
The fitter converts embedded ICC profiles and JPEGs tagged Adobe RGB to sRGB.
It assumes sRGB if color metadata is absent. Saved matches from the earlier
prototype can still be opened.

When the export includes **develop history**, the module's **embedded history**
setting controls how the fit is stored in the exported file. **Compact (16-bit)**
is the default and keeps the grid with reduced precision. **Full precision
(32-bit)** stores the exact fit and can exceed the JPEG metadata size limit.
**Omit JPEG match** leaves the fit out of the exported history and keeps the
other history entries. The choice is saved with each edit. Every option renders
with the full fit, which is also stored in the library and RAW sidecar.

## Build and run the experimental version

This branch is based on darktable 4.6.1. Use a dedicated install prefix and a
separate darktable library and configuration to try the branch.

JPEG match is disabled by default. To enable it on Ubuntu, install the build
tools and development libraries together.

```sh
sudo apt install build-essential cmake git pkg-config perl gettext intltool \
  xsltproc desktop-file-utils zlib1g-dev libglib2.0-dev libgtk-3-dev \
  libjpeg-dev libxml2-dev libpugixml-dev liblensfun-dev libsqlite3-dev \
  libcurl4-openssl-dev libpng-dev libtiff-dev liblcms2-dev libjson-glib-dev \
  librsvg2-dev libexiv2-dev libopencv-dev libeigen3-dev
git submodule update --init --recursive
./build.sh --enable-jpeg-match --prefix "$PWD/install" --install
```

OpenCV and Eigen are needed only when building with JPEG match enabled. For
a build without JPEG match, use a separate build directory and install prefix
so an installed JPEG match plugin from an earlier build stays out of that
installation.

```sh
./build.sh --disable-jpeg-match --build-dir "$PWD/build-no-jpeg-match" \
  --prefix "$PWD/install-no-jpeg-match" --install
```

The equivalent CMake setting is `-DUSE_JPEG_MATCH=ON` or
`-DUSE_JPEG_MATCH=OFF`. Launch the compiled application directly. Use the
prefix you passed to `build.sh` for `prefix` below.

```sh
prefix="$PWD/install"
"$prefix/bin/darktable" --configdir "$PWD/test-config" \
  --cachedir "$PWD/test-cache"
```

If JPEG match fails, expand the module for the cause. Alignment errors show
the number of detected features or consistent matches. Color-fitting errors
show the number of usable pixel pairs or the solver pass that failed. When
launched from a terminal, darktable logs the same error with the image ID and
RAW preview size. Run with `-d imageio` to also log the embedded preview size.

## Sharing the module

A fork with the source changes and a Linux test build lets photographers try it
before an upstream release. Supply the corresponding source and license with
any test binaries. Keep the experimental build on its own configuration and
library while testing.

For a standard darktable release, bring the change forward to the current
development branch and discuss it with darktable maintainers. A pull request
should include the rationale for the module, dependency and packaging choices,
and before/after results on shareable RAW photos from several camera models.
Test first activation, toggling, undo, reopening edits, and exporting with the
fit saved in history. If the maintainers merge the module, it can ship through
darktable's normal releases.
