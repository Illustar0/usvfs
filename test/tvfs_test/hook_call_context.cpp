#include <hookcallcontext.h>
#include <hookcontext.h>
#include <loghelpers.h>
#include <stdexcept>

#include <gtest/gtest.h>

using usvfs::FunctionGroupLock;
using usvfs::HookCallContext;
using usvfs::MutExHookGroup;

TEST(HookCallContextTest, ExceptionAfterCallPreservesResultAndLastError)
{
  const auto invoke = []() -> BOOL {
    BOOL res = FALSE;
    HOOK_START
    PRE_REALCALL
    res = TRUE;
    ::SetLastError(ERROR_ALREADY_EXISTS);
    POST_REALCALL
    ::SetLastError(ERROR_INVALID_DATA);
    throw std::runtime_error("post-call bookkeeping");
    HOOK_END
    return res;
  };
  const auto result = invoke();
  const auto error  = ::GetLastError();
  EXPECT_TRUE(result);
  EXPECT_EQ(ERROR_ALREADY_EXISTS, error);
}

TEST(HookCallContextTest, UngroupedHookIsActiveInsideGroupedHook)
{
  const HookCallContext openFile(MutExHookGroup::OPEN_FILE);

  const HookCallContext ungrouped;

  EXPECT_TRUE(ungrouped.active());
}

TEST(HookCallContextTest, AllGroupsKeepsUngroupedHookInactive)
{
  {
    const FunctionGroupLock allGroups(MutExHookGroup::ALL_GROUPS);

    const HookCallContext ungrouped;

    EXPECT_FALSE(ungrouped.active());
  }
  const HookCallContext afterwards;
  EXPECT_TRUE(afterwards.active());
}
