// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <future>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/hle/kernel/k_server_port.h"
#include "core/hle/service/sm/sm.h"
#include "tests/audio_core/sysmix_test_context.h"

TEST_CASE("Host service waits finish on registration or close", "[core][service]") {
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Service::SM::ServiceManager services{kernel};
    std::promise<bool> registered;
    std::promise<bool> missing;
    auto registered_result = registered.get_future();
    auto missing_result = missing.get_future();
    std::jthread registration_waiter;
    std::jthread close_waiter;
    SCOPE_EXIT { services.Close(); };
    registration_waiter = kernel.RunOnHostCoreProcess(
        "sm-registration", [&] { registered.set_value(services.WaitForService("test:sm")); });
    close_waiter = kernel.RunOnHostCoreProcess(
        "sm-close", [&] { missing.set_value(services.WaitForService("missing")); });

    Kernel::KServerPort* port{};
    REQUIRE(services.RegisterService(&port, "test:sm", 1, {}).IsSuccess());
    SCOPE_EXIT { port->Close(kernel); };
    REQUIRE(registered_result.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
    CHECK(registered_result.get());
    CHECK(missing_result.wait_for(std::chrono::seconds{0}) == std::future_status::timeout);

    services.Close();
    REQUIRE(missing_result.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
    CHECK_FALSE(missing_result.get());
}
