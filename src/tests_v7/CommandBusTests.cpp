#include "qv_core/command_bus.h"
#include "qv_core/str_util.h"
#include <gtest/gtest.h>
#include <string>

namespace {

struct InvokeCounter {
    int calls = 0;
    std::string last_file;
};

bool OnTestInvoke(void* user_ctx, const qv::core::CommandContext& ctx) {
    auto* counter = static_cast<InvokeCounter*>(user_ctx);
    ++counter->calls;
    counter->last_file.assign(ctx.active_file_utf8);
    return true;
}

qv::core::CommandBadge OnTestBadge(void* user_ctx, uint32_t active_when_mask) {
    const uint32_t count = *static_cast<const uint32_t*>(user_ctx);
    return qv::core::CommandBadge{count, (active_when_mask & qv::core::WHEN_IS_OCR_MODE) != 0, true};
}

TEST(CommandBusTests, WhenMaskEnablementAndDispatch) {
    auto bus = qv::core::CreateCommandBus();
    InvokeCounter counter{};

    qv::core::CommandDesc desc{};
    desc.key = "view.rotate_cw";
    desc.title_i18n_key = "Rotate CW";
    desc.icon_id = "rotate_cw";
    desc.group = qv::core::CommandGroup::Transform;
    desc.required_mask = qv::core::WHEN_HAS_IMAGE;
    desc.forbidden_mask = qv::core::WHEN_IS_CROP_MODE | qv::core::WHEN_IS_READONLY;
    desc.invoke = &OnTestInvoke;
    desc.user_ctx = &counter;

    const auto id = bus->RegisterCommand(desc);
    ASSERT_NE(id, qv::core::kInvalidCommandId);

    EXPECT_FALSE(bus->IsEnabled(id, qv::core::WHEN_NONE));
    EXPECT_TRUE(bus->IsEnabled(id, qv::core::WHEN_HAS_IMAGE));
    EXPECT_FALSE(bus->IsEnabled(id, qv::core::WHEN_HAS_IMAGE | qv::core::WHEN_IS_CROP_MODE));
    EXPECT_FALSE(bus->IsEnabled(id, qv::core::WHEN_HAS_IMAGE | qv::core::WHEN_IS_READONLY));

    qv::core::CommandContext ctx{};
    ctx.active_when_mask = qv::core::WHEN_NONE;
    ctx.active_file_utf8 = "D:/photo.jpg";
    EXPECT_FALSE(bus->Dispatch(id, ctx));
    EXPECT_EQ(counter.calls, 0);

    ctx.active_when_mask = qv::core::WHEN_HAS_IMAGE;
    EXPECT_TRUE(bus->DispatchByKey("view.rotate_cw", ctx));
    EXPECT_EQ(counter.calls, 1);
    EXPECT_EQ(counter.last_file, "D:/photo.jpg");
}

TEST(CommandBusTests, InternalStringOwnershipSurvivesTransientBuffersAndRescan) {
    auto bus = qv::core::CreateCommandBus();

    // Register from heap-allocated temporary strings that are immediately destroyed (ASan UAF guard).
    qv::core::CommandId first_id = qv::core::kInvalidCommandId;
    {
        std::string tmp_key = "plugin.com.demo.tool.run";
        std::string tmp_title = "Run Demo Plugin Tool With A Long Heap String";
        std::string tmp_icon = "plugin.com.demo.icon.svg";

        qv::core::CommandDesc desc{};
        desc.key = tmp_key;
        desc.title_i18n_key = tmp_title;
        desc.icon_id = tmp_icon;
        desc.group = qv::core::CommandGroup::Plugin;
        first_id = bus->RegisterCommand(desc);
    }

    // Trigger vector reallocations by registering many additional commands.
    for (int i = 0; i < 64; ++i) {
        std::string k = "plugin.com.other.cmd_" + std::to_string(i);
        qv::core::CommandDesc d{};
        d.key = k;
        d.title_i18n_key = "Other Command";
        d.group = qv::core::CommandGroup::Plugin;
        EXPECT_NE(bus->RegisterCommand(d), qv::core::kInvalidCommandId);
    }

    const auto* found = bus->FindById(first_id);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->key, "plugin.com.demo.tool.run");
    EXPECT_EQ(found->title_i18n_key, "Run Demo Plugin Tool With A Long Heap String");
    EXPECT_EQ(found->icon_id, "plugin.com.demo.icon.svg");

    EXPECT_TRUE(bus->UnregisterByPrefix("plugin.com.demo."));
    EXPECT_EQ(bus->FindByKey("plugin.com.demo.tool.run"), nullptr);
    EXPECT_EQ(bus->AllCommands().size(), 64u);
}

TEST(CommandBusTests, BadgeQueryAndCountClamping) {
    auto bus = qv::core::CreateCommandBus();
    uint32_t badge_count = 142;

    qv::core::CommandDesc desc{};
    desc.key = "plugin.ocr.recognize";
    desc.query_badge = &OnTestBadge;
    desc.user_ctx = &badge_count;
    const auto id = bus->RegisterCommand(desc);

    const auto badge = bus->QueryBadge(id, qv::core::WHEN_IS_OCR_MODE);
    EXPECT_EQ(badge.count, 142u);
    EXPECT_TRUE(badge.highlight);
    EXPECT_TRUE(badge.checked);

    char buf[8]{};
    EXPECT_EQ(qv::core::FormatBadgeCount(0, buf), "");
    EXPECT_EQ(qv::core::FormatBadgeCount(7, buf), "7");
    EXPECT_EQ(qv::core::FormatBadgeCount(99, buf), "99");
    EXPECT_EQ(qv::core::FormatBadgeCount(100, buf), "99+");
    EXPECT_EQ(qv::core::FormatBadgeCount(badge.count, buf), "99+");
}

} // namespace
