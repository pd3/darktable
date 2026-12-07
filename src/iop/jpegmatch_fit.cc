/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "iop/jpegmatch_fit.h"

#include <glib/gi18n.h>

#include <Eigen/Sparse>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#if CV_VERSION_MAJOR >= 5
#include <opencv2/features.hpp>
#include <opencv2/geometry.hpp>
#else
#include <opencv2/calib3d.hpp>
#include <opencv2/features2d.hpp>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <random>
#include <vector>

namespace
{
constexpr int grid_nodes = GRID_EDGE * GRID_EDGE * GRID_EDGE;
constexpr int color_bins = 12;
constexpr int min_inliers = 20;
constexpr int min_samples = 1000;
constexpr int max_samples = 140000;
using Sparse = Eigen::SparseMatrix<double>;
using Triplet = Eigen::Triplet<double>;
using RGBMatrix = Eigen::Matrix<double, Eigen::Dynamic, 3>;

bool align_previews(const cv::Mat &source,
                    cv::Mat &target, cv::Mat &valid, GError **error)
{
  cv::Mat gray_source, gray_target;
  cv::cvtColor(source, gray_source, cv::COLOR_RGB2GRAY);
  cv::cvtColor(target, gray_target, cv::COLOR_RGB2GRAY);
  gray_source.convertTo(gray_source, CV_8U, 255);
  gray_target.convertTo(gray_target, CV_8U, 255);

  const auto sift = cv::SIFT::create(4000);
  std::vector<cv::KeyPoint> source_keys, target_keys;
  cv::Mat source_descriptors, target_descriptors;
  sift->detectAndCompute(gray_source, cv::noArray(), source_keys, source_descriptors);
  sift->detectAndCompute(gray_target, cv::noArray(), target_keys, target_descriptors);

  if(source_descriptors.rows < min_inliers || target_descriptors.rows < min_inliers)
  {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                _("alignment found too few features (RAW %d, JPEG %d, need %d each)"),
                source_descriptors.rows, target_descriptors.rows, min_inliers);
    return false;
  }

  std::vector<std::vector<cv::DMatch>> matches;
  cv::BFMatcher().knnMatch(source_descriptors, target_descriptors, matches, 2);
  std::vector<cv::Point2f> from, to;
  for(const auto &pair : matches)
    if(pair.size() == 2 && pair[0].distance < 0.7f * pair[1].distance)
    {
      from.push_back(source_keys[pair[0].queryIdx].pt);
      to.push_back(target_keys[pair[0].trainIdx].pt);
    }

  cv::Mat inliers, transform;
  if(from.size() >= min_inliers)
    transform = cv::estimateAffinePartial2D(from, to, inliers, cv::RANSAC, 1.5, 5000, .999);
  const int aligned = inliers.empty() ? 0 : cv::countNonZero(inliers);
  if(transform.empty() || aligned < min_inliers)
  {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                _("alignment found %d consistent pairs out of %d candidate matches (need %d)"),
                aligned, static_cast<int>(from.size()), min_inliers);
    return false;
  }

  // Warp only the fitting reference. The module never changes RAW geometry.
  cv::Mat warped;
  cv::warpAffine(target, warped, transform, source.size(), cv::INTER_LINEAR | cv::WARP_INVERSE_MAP);
  target = warped;
  const cv::Mat ones(source.size(), CV_8U, cv::Scalar(1));
  cv::warpAffine(ones, valid, transform, source.size(), cv::INTER_NEAREST | cv::WARP_INVERSE_MAP);
  return true;
}

bool in_range(const cv::Vec3f &pixel)
{
  return std::all_of(pixel.val, pixel.val + 3, [](float value) { return value > .012f && value < .985f; });
}

std::vector<cv::Point> sample_pixels(const cv::Mat &source, const cv::Mat &target, const cv::Mat &valid)
{
  cv::Mat gray, dx, dy;
  cv::cvtColor(source, gray, cv::COLOR_RGB2GRAY);
  cv::Sobel(gray, dx, CV_32F, 1, 0);
  cv::Sobel(gray, dy, CV_32F, 0, 1);

  constexpr int border = 12;
  std::vector<cv::Point> pixels;
  for(int y = border; y < source.rows - border; y++)
    for(int x = border; x < source.cols - border; x++)
    {
      // Hold out whole spatial blocks as in the prototype.
      if((x / 64 + 3 * (y / 64)) % 7 == 0 || !valid.at<uint8_t>(y, x)) continue;
      const float gx = dx.at<float>(y, x), gy = dy.at<float>(y, x);
      if(gx * gx + gy * gy < .01f
         && in_range(source.at<cv::Vec3f>(y, x)) && in_range(target.at<cv::Vec3f>(y, x)))
        pixels.emplace_back(x, y);
    }
  if(pixels.size() <= max_samples) return pixels;

  std::vector<cv::Point> sampled;
  sampled.reserve(max_samples);
  std::mt19937 rng(2026);
  std::sample(pixels.begin(), pixels.end(), std::back_inserter(sampled), max_samples, rng);
  return sampled;
}

int node_index(const int red, const int green, const int blue)
{
  return red + GRID_EDGE * (green + GRID_EDGE * blue);
}

Sparse smoothness_prior()
{
  // Accumulate 10 D^T D with D taking second differences on each axis.
  // Add a small identity prior and stronger black and white anchors.
  constexpr double stencil[] = { 1, -2, 1 };
  constexpr int strides[] = { 1, GRID_EDGE, GRID_EDGE * GRID_EDGE };
  std::vector<Triplet> entries;
  entries.reserve(grid_nodes * 28);
  for(int blue = 0; blue < GRID_EDGE; blue++)
    for(int green = 0; green < GRID_EDGE; green++)
      for(int red = 0; red < GRID_EDGE; red++)
      {
        const int node = node_index(red, green, blue);
        entries.emplace_back(node, node, .05);
        const int coordinates[] = { red, green, blue };
        for(int axis = 0; axis < 3; axis++)
          if(coordinates[axis] + 2 < GRID_EDGE)
            for(int i = 0; i < 3; i++)
              for(int j = 0; j < 3; j++)
                entries.emplace_back(node + i * strides[axis], node + j * strides[axis],
                                     10 * stencil[i] * stencil[j]);
      }
  entries.emplace_back(0, 0, 40);
  entries.emplace_back(grid_nodes - 1, grid_nodes - 1, 40);
  Sparse prior(grid_nodes, grid_nodes);
  prior.setFromTriplets(entries.begin(), entries.end());
  return prior;
}

bool fit_grid(const cv::Mat &source, const cv::Mat &target, const cv::Mat &valid,
              GCancellable *cancel, float *grid, GError **error)
{
  cv::Mat a, b;
  cv::GaussianBlur(source, a, cv::Size(), .9);
  cv::GaussianBlur(target, b, cv::Size(), .9);
  const auto points = sample_pixels(a, b, valid);
  if(points.size() < min_samples)
  {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                _("color fitting found only %d aligned, unclipped, low-gradient pixels (need %d)"),
                static_cast<int>(points.size()), min_samples);
    return false;
  }

  std::vector<Triplet> entries;
  entries.reserve(8 * points.size());
  RGBMatrix delta(points.size(), 3);
  std::vector<int> sample_bins;
  sample_bins.reserve(points.size());
  std::array<int, color_bins * color_bins * color_bins> counts = {};
  for(size_t row = 0; row < points.size(); row++)
  {
    const auto pixel = a.at<cv::Vec3f>(points[row]);
    const auto difference = b.at<cv::Vec3f>(points[row]) - pixel;
    int lower[3], bin[3];
    double fractions[3];
    for(int c = 0; c < 3; c++)
    {
      const double coordinate = double(pixel[c]) * (GRID_EDGE - 1);
      lower[c] = static_cast<int>(coordinate);
      fractions[c] = coordinate - lower[c];
      bin[c] = static_cast<int>(pixel[c] * color_bins);
      delta(row, c) = difference[c];
    }
    const int color = bin[0] + color_bins * (bin[1] + color_bins * bin[2]);
    sample_bins.push_back(color);
    counts[color]++;
    for(int z = 0; z < 2; z++)
      for(int y = 0; y < 2; y++)
        for(int x = 0; x < 2; x++)
        {
          const double weight = (x ? fractions[0] : 1 - fractions[0])
            * (y ? fractions[1] : 1 - fractions[1]) * (z ? fractions[2] : 1 - fractions[2]);
          entries.emplace_back(row, node_index(lower[0] + x, lower[1] + y, lower[2] + z), weight);
        }
  }
  Sparse design(points.size(), grid_nodes);
  design.setFromTriplets(entries.begin(), entries.end());

  Eigen::VectorXd weights(points.size());
  for(size_t row = 0; row < points.size(); row++)
    weights(row) = 1.0 / std::sqrt(counts[sample_bins[row]]);
  const double average = weights.mean();
  for(Eigen::Index row = 0; row < weights.size(); row++)
    weights(row) = std::clamp(weights(row) / average, .25, 4.);
  const Sparse prior = smoothness_prior();
  Eigen::VectorXd robust = weights;
  RGBMatrix correction;
  for(int iteration = 0; iteration < 3; iteration++)
  {
    if(g_cancellable_set_error_if_cancelled(cancel, error)) return false;
    const Sparse weighted = robust.asDiagonal() * design;
    Sparse normal = design.transpose() * weighted;
    normal += prior;

    Eigen::SimplicialLDLT<Sparse> solver(normal);
    if(solver.info() != Eigen::Success)
    {
      g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                  _("could not factor the color fitting system on pass %d"), iteration + 1);
      return false;
    }
    correction = solver.solve(design.transpose() * (robust.asDiagonal() * delta));
    if(solver.info() != Eigen::Success || !correction.allFinite())
    {
      g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                  _("could not solve the color fitting system on pass %d"), iteration + 1);
      return false;
    }
    if(iteration < 2)
    {
      const Eigen::VectorXd residuals = (design * correction - delta).rowwise().norm();
      for(Eigen::Index row = 0; row < robust.size(); row++)
        robust(row) = weights(row) * std::min(1.0, .025 / std::max(residuals(row), 1e-8));
    }
  }
  for(int node = 0; node < grid_nodes; node++)
  {
    const int coordinates[] = { node % GRID_EDGE, (node / GRID_EDGE) % GRID_EDGE,
                                node / (GRID_EDGE * GRID_EDGE) };
    for(int channel = 0; channel < 3; channel++)
      grid[3 * node + channel] = correction(node, channel) + double(coordinates[channel]) / (GRID_EDGE - 1);
  }
  return true;
}
}

gboolean dt_jpegmatch_fit(const float *preview, int width, int height,
                          const uint8_t *reference, int reference_width, int reference_height,
                          GCancellable *cancel, float *grid, GError **error)
{
  const char *stage = _("preparing the previews");
  try
  {
    if(g_cancellable_set_error_if_cancelled(cancel, error)) return FALSE;
    if(std::min(width, height) <= 24 || std::min(reference_width, reference_height) <= 24)
    {
      g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                  _("previews are too small (RAW %d × %d, JPEG %d × %d)"),
                  width, height, reference_width, reference_height);
      return FALSE;
    }
    const cv::Mat input(height, width, CV_32FC3, const_cast<float *>(preview));
    cv::Mat source;
    cv::max(input, 0, source);
    cv::min(source, 1, source);
    if(std::max(width, height) > 1800)
    {
      const double scale = 1800.0 / std::max(width, height);
      cv::resize(source, source, cv::Size(cvRound(width * scale), cvRound(height * scale)),
                 0, 0, cv::INTER_AREA);
    }

    // Downsize before conversion to avoid a full-resolution float copy of the JPEG.
    const cv::Mat jpeg(reference_height, reference_width, CV_8UC4, const_cast<uint8_t *>(reference));
    cv::Mat target;
    cv::resize(jpeg, target, source.size(), 0, 0, cv::INTER_AREA);
    cv::cvtColor(target, target, cv::COLOR_RGBA2RGB);
    target.convertTo(target, CV_32F, 1.0 / 255.0);

    stage = _("aligning the RAW and JPEG previews");
    cv::Mat valid;
    if(!align_previews(source, target, valid, error)
       || g_cancellable_set_error_if_cancelled(cancel, error))
      return FALSE;

    stage = _("fitting the color grid");
    return fit_grid(source, target, valid, cancel, grid, error);
  }
  catch(const std::exception &exception)
  {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                _("error while %s (%s)"), stage, exception.what());
    return FALSE;
  }
}
