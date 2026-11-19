// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <random>
#include <catch2/catch_test_macros.hpp>
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {

using namespace Shader;

class FoldEnvironment final : public Environment {
public:
    FoldEnvironment() {
        stage = Stage::Compute;
    }
    u64 ReadInstruction(u32) override {
        return 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    TextureType ReadTextureType(u32) override {
        return {};
    }
    TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

u32 FoldInsert(u32 base, u32 insert, u32 offset, u32 count) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const auto result =
        ir.BitFieldInsert(ir.Imm32(base), ir.Imm32(insert), ir.Imm32(offset), ir.Imm32(count));
    IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    FoldEnvironment env;
    Optimization::ConstantPropagationPass(env, program);
    const auto value = result.Resolve();
    REQUIRE(value.IsImmediate());
    return value.U32();
}

u32 ReferenceInsert(u32 base, u32 insert, u32 offset, u32 count) {
    for (u32 bit = 0; bit < count; ++bit) {
        const u32 mask = u32{1} << (offset + bit);
        base = (base & ~mask) | (((insert >> bit) & 1U) ? mask : 0U);
    }
    return base;
}

} // namespace

TEST_CASE("Constant bitfield inserts discard high source bits and preserve neighbors",
          "[video_core][shader][constant_bitfield_insert]") {
    CHECK(FoldInsert(0, 0xffffffffU, 8, 8) == 0x0000ff00U);
    CHECK(FoldInsert(0xa5a55a5aU, 0xffff1234U, 8, 8) == 0xa5a5345aU);
    CHECK(FoldInsert(0xa5a55a5aU, 0xffffffffU, 8, 0) == 0xa5a55a5aU);
    CHECK(FoldInsert(0xa5a55a5aU, 0x87654321U, 0, 32) == 0x87654321U);
    CHECK(FoldInsert(0xa5a55a5aU, 0xffffffffU, 32, 0) == 0xa5a55a5aU);
}

TEST_CASE("Constant bitfield inserts match a per-bit reference for every legal field",
          "[video_core][shader][constant_bitfield_insert]") {
    std::mt19937 rng{0x424649U};
    for (u32 offset = 0; offset <= 32; ++offset) {
        for (u32 count = 0; count <= 32 - offset; ++count) {
            for (u32 trial = 0; trial < 16; ++trial) {
                const u32 base = rng(), insert = rng();
                CAPTURE(base, insert, offset, count);
                CHECK(FoldInsert(base, insert, offset, count) ==
                      ReferenceInsert(base, insert, offset, count));
            }
        }
    }
}

TEST_CASE("Constant bitfield inserts cut fields off at bit 31",
          "[video_core][shader][constant_bitfield_insert]") {
    CHECK(FoldInsert(0, 1, 31, 2) == 0x80000000U);
    CHECK(FoldInsert(0, 3, 31, 2) == 0x80000000U);
    CHECK(FoldInsert(0xa5a55a5aU, 0xffffffffU, 24, 16) == 0xffa55a5aU);
    CHECK(FoldInsert(0xa5a55a5aU, 0x00001234U, 24, 16) == 0x34a55a5aU);
    CHECK(FoldInsert(0, 0xffffffffU, 1, 0xffffffffU) == 0xfffffffeU);
    CHECK(FoldInsert(0xa5a55a5aU, 1, 33, 0) == 0xa5a55a5aU);
    CHECK(FoldInsert(0xa5a55a5aU, 1, 0xffffffffU, 2) == 0xa5a55a5aU);
    std::mt19937 rng{0x424650U};
    for (u32 offset = 0; offset < 32; ++offset) {
        for (u32 count = 33 - offset; count <= 40; ++count) {
            const u32 base = rng(), insert = rng();
            CAPTURE(base, insert, offset, count);
            CHECK(FoldInsert(base, insert, offset, count) ==
                  ReferenceInsert(base, insert, offset, 32 - offset));
        }
    }
}
