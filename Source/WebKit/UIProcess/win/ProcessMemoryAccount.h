/*
 * Copyright (C) 2026 carnelian
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1.  Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 * 2.  Redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS "AS IS" AND ANY
 * EXPRESS OR IMPLIED WARRANTIES ARE DISCLAIMED.
 */

#pragma once

#if PLATFORM(WIN)

#include <wtf/Function.h>
#include <wtf/Vector.h>
#include <wtf/ProcessID.h>

namespace WebKit {

// sums the working set, private working set and commit of the ui process and every child process it can
// see, one log line every 15 seconds, no policy. this is the reading half of the browser wide 1 gb budget:
// the engine could not measure the summed number before, only per process numbers from outside tools.
class ProcessMemoryAccount {
public:
    using ProcessIdentityProvider = Function<Vector<ProcessID>()>;
    // called when the summed private working set has been over the ceiling for two samples in a row, at most
    // once every 30 seconds. this is the acting half of the budget: measuring a 944 mb browser and logging
    // the number changes nothing about the 944 mb.
    using PressureHandler = Function<void()>;

    static void startIfEnabled(ProcessIdentityProvider&&, PressureHandler&&);
    static void stop();
};

} // namespace WebKit

#endif // PLATFORM(WIN)
