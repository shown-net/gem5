// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/o3/sml/commit_redirect.hh"
#include "cpu/o3/sml/fetch_path.hh"

#include <gtest/gtest.h>

#include "base/gtest/logging.hh"

namespace gem5::o3
{
namespace
{

using Cause = CommitRedirect::Cause;

TEST(FetchPath, LockAndRevocationAreThreadLocal)
{
    FetchPath first, second;
    EXPECT_TRUE(first.lock());
    EXPECT_FALSE(first.lock());
    EXPECT_TRUE(first.locked());
    EXPECT_TRUE(second.ready());
    EXPECT_FALSE(second.locked());
    first.revoke();
    EXPECT_FALSE(first.ready());
    EXPECT_FALSE(first.lock());
    first.restart();
    EXPECT_TRUE(first.ready());
    EXPECT_TRUE(first.lock());
}

TEST(CommitRedirect, ExpirationIsNotApplication)
{
    CommitRedirect work;
    EXPECT_FALSE(work.pending());
    work.arm();
    for (int edge = 0; edge < 11; ++edge) {
        EXPECT_TRUE(work.pending());
        EXPECT_EQ(work.consume(), Cause::None);
    }
    EXPECT_THROW(work.writeContext(), GTestException);
    work.expire();
    EXPECT_TRUE(work.pending());
    EXPECT_THROW(work.expire(), GTestException);
    EXPECT_EQ(work.consume(), Cause::Trap);
    EXPECT_EQ(work.consume(), Cause::None);
    EXPECT_FALSE(work.pending());
}

TEST(CommitRedirect, ContextWritesCoalesceWithinOneThread)
{
    CommitRedirect threads[2];
    threads[1].arm();
    threads[0].writeContext();
    threads[0].writeContext();
    EXPECT_EQ(threads[0].consume(), Cause::Context);
    EXPECT_EQ(threads[0].consume(), Cause::None);
    EXPECT_TRUE(threads[1].pending());
    threads[1].expire();
    EXPECT_EQ(threads[1].consume(), Cause::Trap);
}

TEST(CommitRedirect, ClearCancelsEveryStage)
{
    CommitRedirect work;
    for (unsigned step = 0; step < 4; ++step) {
        if (step == 1)
            work.writeContext();
        if (step >= 2)
            work.arm();
        if (step == 3)
            work.expire();
        work.clear();
        EXPECT_FALSE(work.pending());
        EXPECT_THROW(work.expire(), GTestException);
        EXPECT_EQ(work.consume(), Cause::None);
    }
}

} // anonymous namespace
} // namespace gem5::o3
