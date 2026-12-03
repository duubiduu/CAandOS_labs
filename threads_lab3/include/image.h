#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct Image {
    int width = 0;
    int height = 0;
    int channels = 0;
    std::vector<std::uint8_t> data;

    bool empty() const;
    std::size_t index(int row, int col) const;

    static Image createEmpty(int width, int height, int channels);
};

Image loadImage(const std::string& path);
void saveImagePng(const std::string& path, const Image& image);
