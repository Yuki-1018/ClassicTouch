// Headless Linux implementation of host::Display with libpng screenshot support.
#include "host/display.h"
#include <png.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace host {

namespace {
class LinuxDisplay final : public Display {
public:
    int w, h;
    DisplayCallbacks cb;
    std::mutex mu;
    std::vector<uint32_t> frame;
    std::atomic<uint64_t> frames{0};

    LinuxDisplay(int ww, int hh, DisplayCallbacks c)
        : w(ww), h(hh), cb(std::move(c)), frame((size_t)ww * hh, 0xff000000u) {}

    void present(const uint32_t* px, int stride) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int y = 0; y < h; ++y) {
                memcpy(&frame[(size_t)y * w], px + (size_t)y * stride, (size_t)w * 4);
            }
        }
        frames.fetch_add(1, std::memory_order_relaxed);
    }

    bool savePNG(const std::string& path) override {
        std::vector<uint32_t> copy;
        {
            std::lock_guard<std::mutex> lk(mu);
            copy = frame;
        }
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) return false;
        png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
        if (!png) { fclose(f); return false; }
        png_infop info = png_create_info_struct(png);
        if (!info || setjmp(png_jmpbuf(png))) {
            png_destroy_write_struct(&png, info ? &info : nullptr);
            fclose(f);
            return false;
        }
        png_init_io(png, f);
        png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 8, PNG_COLOR_TYPE_RGB,
                     PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
        png_write_info(png, info);
        std::vector<uint8_t> row((size_t)w * 3);
        for (int y = 0; y < h; ++y) {
            const uint32_t* src = &copy[(size_t)y * w];
            for (int x = 0; x < w; ++x) {
                uint32_t px = src[x];
                row[x * 3 + 0] = (uint8_t)((px >> 16) & 0xff);  // R
                row[x * 3 + 1] = (uint8_t)((px >> 8) & 0xff);   // G
                row[x * 3 + 2] = (uint8_t)(px & 0xff);          // B
            }
            png_write_row(png, row.data());
        }
        png_write_end(png, nullptr);
        png_destroy_write_struct(&png, &info);
        fclose(f);
        return true;
    }

    void run() override {}
    void quit() override {}
    uint64_t framesPresented() const override { return frames.load(std::memory_order_relaxed); }
    uint64_t framesShown() const override { return frames.load(std::memory_order_relaxed); }
    bool latestFrame(std::vector<uint32_t>& out) override {
        std::lock_guard<std::mutex> lk(mu);
        out = frame;
        return true;
    }
};
}  // namespace

std::unique_ptr<Display> Display::create(int width, int height, const std::string&, DisplayCallbacks cb, bool) {
    return std::make_unique<LinuxDisplay>(width, height, std::move(cb));
}

void start_location() {}

}  // namespace host
