#include "filters.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace {

bool validateAndClampRows(
    const Image& source,
    const Image& result,
    int& startRow,
    int& endRow) {
    if (source.empty()) {
        throw std::invalid_argument("Source image is empty");
    }
    if (source.channels < 1 || source.channels > 4) {
        throw std::invalid_argument("Unsupported channel count");
    }

    const std::size_t expectedSize =
        static_cast<std::size_t>(source.width) *
        static_cast<std::size_t>(source.height) *
        static_cast<std::size_t>(source.channels);
    if (source.data.size() != expectedSize) {
        throw std::invalid_argument("Source image buffer size does not match dimensions");
    }
    if (source.width != result.width ||
        source.height != result.height ||
        source.channels != result.channels ||
        source.data.size() != result.data.size()) {
        throw std::invalid_argument("Source and result image buffers do not match");
    }

    startRow = std::clamp(startRow, 0, source.height);
    endRow = std::clamp(endRow, startRow, source.height);
    return startRow < endRow;
}

}

void applyGrayscale(
    const Image& source,
    Image& result,
    int startRow,
    int endRow) {
    if (!validateAndClampRows(source, result, startRow, endRow)) {
        return;
    }

    const int width = source.width;
    const int channels = source.channels;

    for (int row = startRow; row < endRow; ++row) {
        for (int col = 0; col < width; ++col) {
            const std::size_t idx = source.index(row, col);

            if (channels < 3) {
                for (int c = 0; c < channels; ++c) {
                    result.data[idx + static_cast<std::size_t>(c)] =
                        source.data[idx + static_cast<std::size_t>(c)];
                }
                continue;
            }

            const double r = source.data[idx];
            const double g = source.data[idx + 1];
            const double b = source.data[idx + 2];
            const auto gray = static_cast<std::uint8_t>(
                std::clamp(static_cast<int>(std::lround(0.299 * r + 0.587 * g + 0.114 * b)), 0, 255));

            result.data[idx] = gray;
            result.data[idx + 1] = gray;
            result.data[idx + 2] = gray;

            if (channels == 4) {
                result.data[idx + 3] = source.data[idx + 3];
            }
        }
    }
}

void applyInvert(
    const Image& source,
    Image& result,
    int startRow,
    int endRow) {
    if (!validateAndClampRows(source, result, startRow, endRow)) {
        return;
    }

    const int width = source.width;
    const int channels = source.channels;
    const int colorChannels = (channels == 2 || channels == 4) ? channels - 1 : channels;

    for (int row = startRow; row < endRow; ++row) {
        for (int col = 0; col < width; ++col) {
            const std::size_t idx = source.index(row, col);

            for (int c = 0; c < colorChannels; ++c) {
                const auto ch = static_cast<std::size_t>(c);
                result.data[idx + ch] = static_cast<std::uint8_t>(255 - source.data[idx + ch]);
            }
            if (colorChannels < channels) {
                const auto alpha = static_cast<std::size_t>(colorChannels);
                result.data[idx + alpha] = source.data[idx + alpha];
            }
        }
    }
}

void applyBoxBlur(
    const Image& source,
    Image& result,
    int startRow,
    int endRow,
    int radius) {
    if (radius < 0) {
        throw std::invalid_argument("Blur radius must be non-negative");
    }
    if (!validateAndClampRows(source, result, startRow, endRow)) {
        return;
    }

    const int width = source.width;
    const int height = source.height;
    const int channels = source.channels;

    if (radius == 0) {
        const auto begin = static_cast<std::ptrdiff_t>(source.index(startRow, 0));
        const auto end = static_cast<std::ptrdiff_t>(source.index(endRow, 0));
        std::copy(source.data.begin() + begin, source.data.begin() + end, result.data.begin() + begin);
        return;
    }

    for (int row = startRow; row < endRow; ++row) {
        const int y0 = std::max(0, row - radius);
        const int y1 = std::min(height - 1, row + radius);

        for (int col = 0; col < width; ++col) {
            const int x0 = std::max(0, col - radius);
            const int x1 = std::min(width - 1, col + radius);

            std::int64_t sums[4] = {0, 0, 0, 0};
            const std::int64_t count =
                static_cast<std::int64_t>(y1 - y0 + 1) *
                static_cast<std::int64_t>(x1 - x0 + 1);

            for (int ny = y0; ny <= y1; ++ny) {
                for (int nx = x0; nx <= x1; ++nx) {
                    const std::size_t nIdx = source.index(ny, nx);
                    for (int c = 0; c < channels; ++c) {
                        sums[c] += source.data[nIdx + static_cast<std::size_t>(c)];
                    }
                }
            }

            const std::size_t dstIdx = result.index(row, col);
            for (int c = 0; c < channels; ++c) {
                result.data[dstIdx + static_cast<std::size_t>(c)] =
                    static_cast<std::uint8_t>(sums[c] / count);
            }
        }
    }
}

void applyFilter(
    FilterType filter,
    const Image& source,
    Image& result,
    int startRow,
    int endRow,
    int blurRadius) {
    switch (filter) {
        case FilterType::Grayscale:
            applyGrayscale(source, result, startRow, endRow);
            break;
        case FilterType::Invert:
            applyInvert(source, result, startRow, endRow);
            break;
        case FilterType::BoxBlur:
            applyBoxBlur(source, result, startRow, endRow, blurRadius);
            break;
        default:
            throw std::invalid_argument("Unknown filter type");
    }
}
