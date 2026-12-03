#include "blocking_queue.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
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

enum class FilterType {
    Grayscale,
    Invert,
    BoxBlur
};

void applyGrayscale(const Image& source, Image& result, int startRow, int endRow);
void applyInvert(const Image& source, Image& result, int startRow, int endRow);
void applyBoxBlur(const Image& source, Image& result, int startRow, int endRow, int radius = 3);
void applyFilter(FilterType filter, const Image& source, Image& result,
                 int startRow, int endRow, int blurRadius = 3);

struct Task {
    int startRow;
    int endRow;
};

int main() {
    constexpr int imageHeight = 1080;
    constexpr int rowsPerTask = 54;
    constexpr int workerCount = 4;

    BlockingQueue<Task> tasks;
    std::mutex consoleMutex;
    std::vector<std::vector<Task>> completed(workerCount);
    std::vector<std::thread> workers;

    for (int id = 0; id < workerCount; ++id) {
        workers.emplace_back([&, id] {
            Task task{};
            while (tasks.pop(task)) {
                const int taskNumber = task.startRow / rowsPerTask + 1;
                {
                    std::lock_guard<std::mutex> lock(consoleMutex);
                    std::cout << "Worker " << id + 1 << " START task " << taskNumber
                              << " (rows " << task.startRow << "-" << task.endRow - 1 << ")" << std::endl;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                completed[id].push_back(task);
                {
                    std::lock_guard<std::mutex> lock(consoleMutex);
                    std::cout << "Worker " << id + 1 << " DONE  task " << taskNumber
                              << " (rows " << task.startRow << "-" << task.endRow - 1 << ")" << std::endl;
                }
            }
        });
    }

    for (int start = 0; start < imageHeight; start += rowsPerTask) {
        tasks.push(Task{start, std::min(start + rowsPerTask, imageHeight)});
    }
    tasks.close();

    for (auto& worker : workers) worker.join();

    std::vector<int> visits(imageHeight, 0);
    for (int id = 0; id < workerCount; ++id) {
        std::cout << "Worker " << id + 1 << ": " << completed[id].size() << " tasks\n";
        for (const Task& task : completed[id]) {
            for (int row = task.startRow; row < task.endRow; ++row) ++visits[row];
        }
    }
    if (std::all_of(visits.begin(), visits.end(), [](int n) { return n == 1; })) {
        std::cout << "OK: every row was processed exactly once.\n";
        return 0;
    }
    std::cerr << "Error: some rows were missed or processed more than once.\n";
    return 1;
}
