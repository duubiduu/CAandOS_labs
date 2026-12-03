#pragma once

#include "image.h"

enum class FilterType {
    Grayscale,
    Invert,
    BoxBlur
};

void applyGrayscale(
    const Image& source,
    Image& result,
    int startRow,
    int endRow);

void applyInvert(
    const Image& source,
    Image& result,
    int startRow,
    int endRow);

void applyBoxBlur(
    const Image& source,
    Image& result,
    int startRow,
    int endRow);

void applyFilter(
    FilterType filter,
    const Image& source,
    Image& result,
    int startRow,
    int endRow);
