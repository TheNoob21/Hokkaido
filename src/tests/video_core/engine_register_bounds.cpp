// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/kepler_memory.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/memory_manager.h"

namespace {

/// A method header can name this many methods, and one that counts up can go as far again.
constexpr u32 NumMethods = 0x4000;

/// An engine and the memory a register write past its register file would land in.
template <typename Engine>
struct GuardedEngine {
    explicit GuardedEngine(Tegra::MemoryManager& memory_manager) : engine{memory_manager} {}

    Engine engine;
    std::array<u32, NumMethods> guard{};
};

/// Sends every method from `num_regs` on, through the sink and directly, and checks that nothing
/// behind the registers changes. `registers_end` returns the address right after them.
template <typename Engine, typename RegistersEnd>
void CheckMethodsPastTheRegisters(u32 num_regs, RegistersEnd&& registers_end) {
    ScopedSystemTestContext context;
    Core::System system;
    Tegra::MemoryManager memory_manager{system};
    const auto guarded = std::make_unique<GuardedEngine<Engine>>(memory_manager);
    Engine& engine = guarded->engine;

    const auto bytes_behind = [&] {
        const u8* const begin = reinterpret_cast<const u8*>(registers_end(engine));
        const u8* const end = reinterpret_cast<const u8*>(guarded.get() + 1);
        return std::vector<u8>(begin, end);
    };
    const std::vector<u8> before = bytes_behind();

    for (u32 method = num_regs; method < NumMethods; ++method) {
        engine.method_sink.emplace_back(method, 0xDEADBEEF);
    }
    engine.ConsumeSink(system);
    REQUIRE(engine.method_sink.empty());
    REQUIRE(bytes_behind() == before);

    constexpr std::array<u32, 3> words{0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF};
    for (u32 method = num_regs; method < NumMethods; ++method) {
        engine.CallMethod(system, method, 0xDEADBEEF, true);
        engine.CallMultiMethod(system, method, words.data(), static_cast<u32>(words.size()),
                               static_cast<u32>(words.size()));
    }
    REQUIRE(bytes_behind() == before);

    // The last register is still written.
    engine.method_sink.emplace_back(num_regs - 1, 0x12345678);
    engine.ConsumeSink(system);
    u32 last{};
    std::memcpy(&last, reinterpret_cast<const u8*>(registers_end(engine)) - sizeof(u32),
                sizeof(last));
    REQUIRE(last == 0x12345678);
    REQUIRE(bytes_behind() == before);
}

} // Anonymous namespace

TEST_CASE("Methods past an engine's register file are dropped", "[video_core][engines]") {
    using namespace Tegra::Engines;
    SECTION("KeplerMemory") {
        CheckMethodsPastTheRegisters<KeplerMemory>(
            KeplerMemory::Regs::NUM_REGS,
            [](const KeplerMemory& engine) { return &engine.regs + 1; });
    }
    SECTION("Fermi2D") {
        CheckMethodsPastTheRegisters<Fermi2D>(
            Fermi2D::Regs::NUM_REGS, [](const Fermi2D& engine) { return &engine.regs + 1; });
    }
    SECTION("MaxwellDMA") {
        // Its registers are private, and its last member.
        CheckMethodsPastTheRegisters<MaxwellDMA>(
            0x800, [](const MaxwellDMA& engine) { return &engine + 1; });
    }
}
