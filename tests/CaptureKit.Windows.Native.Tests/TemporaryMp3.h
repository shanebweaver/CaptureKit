#pragma once
#include "CppUnitTest.h"
#include <filesystem>

namespace CaptureInteropTests
{
    struct TemporaryMp3
    {
        std::filesystem::path directory;
        std::filesystem::path path;

        TemporaryMp3()
        {
            using Microsoft::VisualStudio::CppUnitTestFramework::Assert;
            GUID id{};
            Assert::AreEqual(S_OK, CoCreateGuid(&id));
            wchar_t name[40]{};
            Assert::IsTrue(StringFromGUID2(id, name, ARRAYSIZE(name)) > 0);
            directory = std::filesystem::temp_directory_path() / name;
            Assert::IsTrue(std::filesystem::create_directory(directory));
            path = directory / "test.mp3";
        }

        ~TemporaryMp3()
        {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            std::filesystem::remove(directory, ec);
        }
    };
}
