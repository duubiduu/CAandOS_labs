#include "image.h"

#include <memory>
#include <stdexcept>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

bool Image::empty() const {
    return width <= 0 || height <= 0 || channels <= 0 || data.empty();
}

std::size_t Image::index(int row, int col) const {
    return (static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
            static_cast<std::size_t>(col)) *
           static_cast<std::size_t>(channels);
}

Image Image::createEmpty(int width, int height, int channels) {
    if (width <= 0 || height <= 0 || channels <= 0 || channels > 4) {
        throw std::invalid_argument("Недопустимые размеры изображения или количество каналов");
    }

    Image img;
    img.width = width;
    img.height = height;
    img.channels = channels;
    img.data.assign(
        static_cast<std::size_t>(width) *
            static_cast<std::size_t>(height) *
            static_cast<std::size_t>(channels),
        0);
    return img;
}

Image loadImage(const std::string& path) {
    int width = 0;
    int height = 0;
    int channels = 0;

    unsigned char* raw = stbi_load(path.c_str(), &width, &height, &channels, 0);
    if (!raw) {
        throw std::runtime_error(
            "Не удалось загрузить изображение '" + path + "'. ошибка из библиотеки stb: " + stbi_failure_reason());
    }

    std::unique_ptr<unsigned char, decltype(&stbi_image_free)> guard(
        raw, &stbi_image_free);

    Image img;
    img.width = width;
    img.height = height;
    img.channels = channels;

    const std::size_t totalBytes =
        static_cast<std::size_t>(width) *
        static_cast<std::size_t>(height) *
        static_cast<std::size_t>(channels);

    img.data.assign(raw, raw + totalBytes);
    return img;
}

void saveImagePng(const std::string& path, const Image& image) {
    if (image.empty()) {
        throw std::invalid_argument("Нельзя сохранить пустое изображение");
    }
    if (image.channels < 1 || image.channels > 4) {
        throw std::invalid_argument("Неподдерживаемое количество каналов изображения");
    }

    const std::size_t expectedSize =
        static_cast<std::size_t>(image.width) *
        static_cast<std::size_t>(image.height) *
        static_cast<std::size_t>(image.channels);
    if (image.data.size() != expectedSize) {
        throw std::invalid_argument("Размер массива пикселей не соответствует размерам изображения");
    }

    const int stride = image.width * image.channels;
    const int ok = stbi_write_png(
        path.c_str(),
        image.width,
        image.height,
        image.channels,
        image.data.data(),
        stride);

    if (!ok) {
        throw std::runtime_error("Не удалось сохранить изображение PNG в файл '" + path + "'");
    }
}
