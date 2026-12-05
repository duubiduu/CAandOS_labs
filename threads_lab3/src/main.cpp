#include "blocking_queue.h"
#include "filters.h"

#include <exception>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <chrono>

struct Task {
    int number;
    int startRow;
    int endRow;
};

void printTaskStatus(std::mutex& consoleMutex, int workerId, const Task& task, const char* status) {
    std::lock_guard<std::mutex> lock(consoleMutex);
    std::cout << "Поток " << workerId + 1 << ": " << status << " задание " << task.number
              << " (строки " << task.startRow << "-" << task.endRow - 1 << ")" << std::endl;
}

int main(int argc, char* argv[]) {
    if (argc != 4) {
        std::cerr << "Использование: image_processor <входной файл> <результат.png> <grayscale|invert|blur>\n";
        std::cerr << "Фильтры: grayscale - оттенки серого, invert - инверсия, blur - размытие\n";
        return 1;
    }
    const std::string filterName = argv[3];
    FilterType filter;
    if (filterName == "grayscale") {
        filter = FilterType::Grayscale;
    } else if (filterName == "invert") {
        filter = FilterType::Invert;
    } else if (filterName == "blur") {
        filter = FilterType::BoxBlur;
    } else {
        std::cerr << "Ошибка: неизвестный фильтр " << filterName << ". нужно выбрать что-то из grayscale, invert или blur\n";
        return 1;
    }
    try {
        const Image source = loadImage(argv[1]);
        if (source.height != 1080) {
            std::cerr << "Ошибка: высота изображения должна быть 1080 пикселей. получено: " << source.height << "\n";
            return 1;
        }
        Image result = Image::createEmpty(source.width, source.height, source.channels);
        constexpr int taskCount = 20;
        constexpr int workerCount = 4;
        BlockingQueue<Task> tasks;
        std::mutex consoleMutex;
        std::mutex errorMutex;
        std::exception_ptr error;
        std::vector<std::thread> workers;
        try {
            for (int id = 0; id < workerCount; ++id) {
                workers.emplace_back([&, id] {
                    Task task{};
                    while (tasks.pop(task)) {
                        try {
                            printTaskStatus(consoleMutex, id, task, "начал");

                            // if (id == 1) {
                            //     std::this_thread::sleep_for(std::chrono::milliseconds(100));
                            // }

                            applyFilter(filter, source, result, task.startRow, task.endRow);
                            printTaskStatus(consoleMutex, id, task, "завершил");
                        } catch (...) {
                            std::lock_guard<std::mutex> lock(errorMutex);
                            if (!error) {
                                error = std::current_exception();
                            }
                        }
                    }
                });
            }
            for (int i = 0; i < taskCount; ++i) {
                const int start = static_cast<int>(static_cast<long long>(i) * source.height / taskCount);
                const int end = static_cast<int>(static_cast<long long>(i + 1) * source.height / taskCount);
                tasks.push(Task{i + 1, start, end});
            }
        } catch (...) {
            tasks.close();
            for (auto& worker : workers) {
                worker.join();
            }
            throw;
        }
        tasks.close();
        for (auto& worker : workers) {
            worker.join();
        }
        if (error) {
            std::rethrow_exception(error);
        }
        saveImagePng(argv[2], result);
        std::cout << "Результат сохранён: " << argv[2] << "\n";
    } catch (const std::exception& e) {
        std::cerr << "Ошибка: " << e.what() << "\n";
        return 1;
    }
    return 0;
}