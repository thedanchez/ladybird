/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include <AK/Array.h>
#include <LibTest/TestCase.h>
#include <LibWebView/Application.h>

// A kiosk browser shows one page and nothing of the browser. A DevTools server would let any process on the machine
// run script in that page, with no authentication, so a kiosk browser does not start one, however it is asked.

TEST_CASE(a_kiosk_browser_refuses_to_enable_devtools)
{
    Test::HeadlessTestEnvironment environment { "TestKioskDevTools"sv };

    auto app = TRY_OR_FAIL(environment.create_application(Array { "--kiosk"sv }));
    EXPECT(app->toggle_devtools_enabled().is_error());
    EXPECT(!app->devtools_enabled());
}
