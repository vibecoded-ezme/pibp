#include "pibp.h"
#include "worker.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            std::fprintf(stderr, "check failed at %s:%d: %s\n", __FILE__,    \
                         __LINE__, #condition);                              \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

namespace
{
std::vector<uint8_t>
make_pixels(uint32_t width, uint32_t height, uint32_t seed)
{
    std::vector<uint8_t> data(static_cast<size_t>(width) * height * 3U);
    uint32_t value = seed;
    for (uint8_t& byte : data) {
        value = value * 1664525U + 1013904223U;
        byte = static_cast<uint8_t>(value >> 24U);
    }
    return data;
}

void
set_rgb_image(pibp_infop info,
              uint32_t width,
              uint32_t height,
              const std::vector<uint8_t>& pixels)
{
    CHECK(pibp_set_ihdr(info, width, height, 8, 2, 0, 0, 0) == PIBP_OK);
    CHECK(pibp_set_image_data(info, pixels.data(), pixels.size()) == PIBP_OK);
}

pibp_structp
new_write_context(pibp_infop* info)
{
    pibp_structp write = pibp_create_write_struct();
    CHECK(write != nullptr);
    *info = pibp_create_info_struct(write);
    CHECK(*info != nullptr);
    CHECK(pibp_set_write_memory(write) == PIBP_OK);
    return write;
}

void
check_encode_recovery(pibp_structp write,
                      pibp_infop info,
                      uint32_t width,
                      uint32_t height,
                      const std::vector<uint8_t>& pixels)
{
    set_rgb_image(info, width, height, pixels);
    CHECK(pibp_write_info(write, info) == PIBP_OK);
    CHECK(pibp_write_image(write, info) == PIBP_OK);
    CHECK(pibp_write_end(write) == PIBP_OK);
    size_t size = 0;
    const uint8_t* output = pibp_get_output_data(info, &size);
    CHECK(output != nullptr);
    CHECK(size != 0);
}

void
test_encode_worker_failures()
{
    constexpr uint32_t WIDTH = 512;
    constexpr uint32_t HEIGHT = 512;
    const std::vector<uint8_t> pixels =
        make_pixels(WIDTH, HEIGHT, 11);
    pibp_infop info = nullptr;
    pibp_structp write = new_write_context(&info);
    CHECK(pibp_set_threads(write, 4) == PIBP_OK);
    CHECK(pibp_set_block_size(write, 4096) == PIBP_OK);
    CHECK(pibp_set_cutoff(write, 0) == PIBP_OK);
    CHECK(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);

    struct Scenario
    {
        int fail_after;
        bool allocation_failure;
        pibp_error expected;
    };
    const Scenario scenarios[] = {
        { 0, false, PIBP_ERROR },
        { 1, false, PIBP_ERROR },
        { 0, true, PIBP_OUT_OF_MEMORY },
        { 1, true, PIBP_OUT_OF_MEMORY },
    };
    for (const Scenario& scenario : scenarios) {
        set_rgb_image(info, WIDTH, HEIGHT, pixels);
        CHECK(pibp_write_info(write, info) == PIBP_OK);
        pibp::test::configure_worker_failure(scenario.fail_after,
                                             scenario.allocation_failure);
        const pibp_error status = pibp_write_image(write, info);
        pibp::test::reset_worker_failure();
        CHECK(status == scenario.expected);
        CHECK(pibp_get_error(write) == scenario.expected);
        if (scenario.fail_after > 0) {
            CHECK(pibp::test::worker_start_count() >= 1);
        }
        // Failed writes invalidate handles and leave no output exposed.
        size_t stale_size = 123;
        CHECK(pibp_get_output_data(info, &stale_size) == nullptr);
        CHECK(stale_size == 0);
        CHECK(pibp_get_output_bytes(info) == 0);
        CHECK(pibp_write_end(write) == PIBP_ERROR);

        // The context remains reusable after reconfiguring a new image.
        check_encode_recovery(write, info, WIDTH, HEIGHT, pixels);
        CHECK(pibp_get_error(write) == PIBP_OK);
    }

    // Exercise the filter-selection worker pool as well.
    CHECK(pibp_set_filter(write, PIBP_FILTER_AUTO) == PIBP_OK);
    set_rgb_image(info, WIDTH, HEIGHT, pixels);
    CHECK(pibp_write_info(write, info) == PIBP_OK);
    pibp::test::configure_worker_failure(1, false);
    CHECK(pibp_write_image(write, info) == PIBP_ERROR);
    CHECK(pibp::test::worker_start_count() >= 1);
    pibp::test::reset_worker_failure();
    CHECK(pibp_get_output_data(info, nullptr) == nullptr);
    check_encode_recovery(write, info, WIDTH, HEIGHT, pixels);

    pibp_destroy_write_struct(&write);
}

std::vector<uint8_t>
build_apng_memory()
{
    pibp_infop info = nullptr;
    pibp_structp write = new_write_context(&info);
    CHECK(pibp_set_threads(write, 1) == PIBP_OK);
    CHECK(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    const std::vector<uint8_t> rgba(4U * 4U * 4U, 0x80);
    CHECK(pibp_set_ihdr(info, 4, 4, 8, 6, 0, 0, 0) == PIBP_OK);
    CHECK(pibp_set_image_data(info, rgba.data(), rgba.size()) == PIBP_OK);
    CHECK(pibp_set_animation_control(info, 3, 2) == PIBP_OK);

    pibp_frame_info frame;
    std::memset(&frame, 0, sizeof(frame));
    frame.width = 4;
    frame.height = 4;
    frame.delay_num = 1;
    frame.delay_den = 10;
    frame.is_default_image = 1;
    CHECK(pibp_add_frame(info, &frame, nullptr, 0) == PIBP_OK);

    for (int i = 0; i < 2; ++i) {
        std::memset(&frame, 0, sizeof(frame));
        frame.width = 4;
        frame.height = 4;
        frame.delay_num = 1;
        frame.delay_den = 10;
        frame.dispose_op = 1;
        frame.blend_op = 1;
        const uint8_t colors[2][4] = {
            { 255, 0, 0, 255 },
            { 0, 255, 0, 255 },
        };
        std::vector<uint8_t> pixels(4U * 4U * 4U);
        for (size_t p = 0; p < 16; ++p) {
            std::memcpy(pixels.data() + p * 4U, colors[i], 4);
        }
        CHECK(pibp_add_frame(info, &frame, pixels.data(), pixels.size())
              == PIBP_OK);
    }
    CHECK(pibp_write_info(write, info) == PIBP_OK);
    CHECK(pibp_write_image(write, info) == PIBP_OK);
    CHECK(pibp_write_end(write) == PIBP_OK);
    size_t size = 0;
    const uint8_t* output = pibp_get_output_data(info, &size);
    CHECK(output != nullptr && size != 0);
    std::vector<uint8_t> bytes(output, output + size);
    pibp_destroy_write_struct(&write);
    return bytes;
}

void
check_apng_decode_recovery(const std::vector<uint8_t>& apng)
{
    pibp_structp read = pibp_create_read_struct();
    CHECK(read != nullptr);
    pibp_infop info = pibp_create_info_struct(read);
    CHECK(info != nullptr);
    CHECK(pibp_set_threads(read, 2) == PIBP_OK);
    CHECK(pibp_set_read_memory(read, apng.data(), apng.size()) == PIBP_OK);
    CHECK(pibp_read_info(read, info) == PIBP_OK);
    CHECK(pibp_read_image(read, info) == PIBP_OK);
    CHECK(pibp_read_end(read) == PIBP_OK);
    CHECK(pibp_get_width(info) == 4 && pibp_get_height(info) == 4);
    CHECK(pibp_is_animated(info) == 1);
    CHECK(pibp_get_frame_count(info) == 3);
    pibp_destroy_read_struct(&read);
}

void
test_decode_worker_failures()
{
    const std::vector<uint8_t> apng = build_apng_memory();
    pibp_structp read = pibp_create_read_struct();
    CHECK(read != nullptr);
    pibp_infop info = pibp_create_info_struct(read);
    CHECK(info != nullptr);
    CHECK(pibp_set_threads(read, 2) == PIBP_OK);
    CHECK(pibp_set_read_memory(read, apng.data(), apng.size()) == PIBP_OK);

    struct Scenario
    {
        int fail_after;
        bool allocation_failure;
        pibp_error expected;
    };
    const Scenario scenarios[] = {
        { 0, false, PIBP_ERROR },
        { 1, false, PIBP_ERROR },
        { 0, true, PIBP_OUT_OF_MEMORY },
        { 1, true, PIBP_OUT_OF_MEMORY },
    };
    for (const Scenario& scenario : scenarios) {
        pibp::test::configure_worker_failure(scenario.fail_after,
                                             scenario.allocation_failure);
        const pibp_error status = pibp_read_info(read, info);
        pibp::test::reset_worker_failure();
        CHECK(status == scenario.expected);
        CHECK(pibp_get_error(read) == scenario.expected);
        if (scenario.fail_after > 0) {
            CHECK(pibp::test::worker_start_count() >= 1);
        }
        CHECK(pibp_get_width(info) == 0);
        size_t size = 123;
        CHECK(pibp_get_image_data(info, &size) == nullptr);
        CHECK(size == 0);
        CHECK(pibp_read_image(read, info) == PIBP_ERROR);
        CHECK(pibp_read_end(read) == PIBP_ERROR);

        pibp::test::reset_worker_failure();
        CHECK(pibp_read_info(read, info) == PIBP_OK);
        CHECK(pibp_read_image(read, info) == PIBP_OK);
        CHECK(pibp_read_end(read) == PIBP_OK);
        CHECK(pibp_get_width(info) == 4);
        CHECK(pibp_get_frame_count(info) == 3);
        // Prepare for the next failure iteration with a fresh input reset.
        CHECK(pibp_set_read_memory(read, apng.data(), apng.size()) == PIBP_OK);
    }

    pibp_destroy_read_struct(&read);
    check_apng_decode_recovery(apng);
}

std::vector<uint8_t>
build_solid_single_chunk_png(uint32_t width, uint32_t height)
{
    pibp_infop info = nullptr;
    pibp_structp write = new_write_context(&info);
    CHECK(pibp_set_threads(write, 1) == PIBP_OK);
    CHECK(pibp_set_compression_level(write, 1) == PIBP_OK);
    CHECK(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
    CHECK(pibp_set_cutoff(write, 16U * 1024U * 1024U) == PIBP_OK);
    const size_t size = static_cast<size_t>(width) * height * 3U;
    const std::vector<uint8_t> pixels(size, 0x40);
    set_rgb_image(info, width, height, pixels);
    CHECK(pibp_write_info(write, info) == PIBP_OK);
    CHECK(pibp_write_image(write, info) == PIBP_OK);
    CHECK(pibp_write_end(write) == PIBP_OK);
    size_t output_size = 0;
    const uint8_t* output = pibp_get_output_data(info, &output_size);
    CHECK(output != nullptr && output_size != 0);
    std::vector<uint8_t> bytes(output, output + output_size);
    pibp_destroy_write_struct(&write);
    return bytes;
}

void
test_unfilter_worker_failure()
{
    const std::vector<uint8_t> png =
        build_solid_single_chunk_png(1536, 1024);
    pibp_structp read = pibp_create_read_struct();
    CHECK(read != nullptr);
    pibp_infop info = pibp_create_info_struct(read);
    CHECK(info != nullptr);
    CHECK(pibp_set_threads(read, 2) == PIBP_OK);
    CHECK(pibp_set_read_memory(read, png.data(), png.size()) == PIBP_OK);

    pibp::test::configure_worker_failure(0, false);
    CHECK(pibp_read_info(read, info) == PIBP_ERROR);
    pibp::test::reset_worker_failure();
    CHECK(pibp_get_width(info) == 0);

    pibp::test::configure_worker_failure(0, true);
    CHECK(pibp_read_info(read, info) == PIBP_OUT_OF_MEMORY);
    pibp::test::reset_worker_failure();
    CHECK(pibp_get_width(info) == 0);

    CHECK(pibp_read_info(read, info) == PIBP_OK);
    CHECK(pibp_read_image(read, info) == PIBP_OK);
    CHECK(pibp_read_end(read) == PIBP_OK);
    CHECK(pibp_get_width(info) == 1536);
    CHECK(pibp_get_height(info) == 1024);
    pibp_destroy_read_struct(&read);
}

void
test_concurrent_independent_contexts()
{
    const std::vector<uint8_t> pixels = make_pixels(64, 64, 99);
    std::atomic<bool> failed{ false };
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            try {
                for (int iteration = 0; iteration < 3; ++iteration) {
                    pibp_structp write = pibp_create_write_struct();
                    CHECK(write != nullptr);
                    pibp_infop winfo = pibp_create_info_struct(write);
                    CHECK(winfo != nullptr);
                    CHECK(pibp_set_threads(write, 2) == PIBP_OK);
                    CHECK(pibp_set_filter(write, PIBP_FILTER_NONE) == PIBP_OK);
                    CHECK(pibp_set_write_memory(write) == PIBP_OK);
                    set_rgb_image(winfo, 64, 64, pixels);
                    CHECK(pibp_write_info(write, winfo) == PIBP_OK);
                    CHECK(pibp_write_image(write, winfo) == PIBP_OK);
                    CHECK(pibp_write_end(write) == PIBP_OK);
                    size_t size = 0;
                    const uint8_t* output =
                        pibp_get_output_data(winfo, &size);
                    CHECK(output != nullptr && size != 0);
                    std::vector<uint8_t> png(output, output + size);
                    pibp_destroy_write_struct(&write);

                    pibp_structp read = pibp_create_read_struct();
                    CHECK(read != nullptr);
                    pibp_infop rinfo = pibp_create_info_struct(read);
                    CHECK(rinfo != nullptr);
                    CHECK(pibp_set_threads(read, 2) == PIBP_OK);
                    CHECK(pibp_set_read_memory(read, png.data(), png.size())
                          == PIBP_OK);
                    CHECK(pibp_read_info(read, rinfo) == PIBP_OK);
                    CHECK(pibp_read_image(read, rinfo) == PIBP_OK);
                    CHECK(pibp_read_end(read) == PIBP_OK);
                    CHECK(pibp_get_width(rinfo) == 64);
                    size_t decoded_size = 0;
                    const uint8_t* decoded =
                        pibp_get_image_data(rinfo, &decoded_size);
                    CHECK(decoded != nullptr
                          && decoded_size == pixels.size());
                    CHECK(std::memcmp(decoded, pixels.data(), pixels.size())
                          == 0);
                    pibp_destroy_read_struct(&read);
                    (void)t;
                }
            } catch (...) {
                failed.store(true);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(!failed.load());
    CHECK(pibp::test::worker_start_count() > 0);
}

}  // namespace

int
main()
{
    pibp::test::reset_worker_failure();
    test_encode_worker_failures();
    test_decode_worker_failures();
    pibp::test::reset_worker_failure();
    test_unfilter_worker_failure();
    pibp::test::reset_worker_failure();
    test_concurrent_independent_contexts();
    std::puts("worker failure tests passed");
    return 0;
}
