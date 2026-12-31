#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/document/value.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types.hpp>

#include <catch2/catch_test_macros.hpp>

import gb.server.game.core;

using namespace gb::game;
using bsoncxx::builder::basic::kvp;
using bsoncxx::builder::basic::make_document;

namespace
{
std::string DocBytes(const bsoncxx::document::value& doc)
{
    const auto view = doc.view();
    return std::string(reinterpret_cast<const char*>(view.data()), view.length());
}

int64_t FindInt(const bsoncxx::document::view& view, const char* key, bool& found)
{
    // bsoncxx 的 const_iterator 只在非 const 迭代器对象上提供 operator-> / operator*。
    auto it = view.find(key);
    found = (it != view.end());
    if (!found)
        return 0;
    switch (it->type())
    {
    case bsoncxx::type::k_int32:  return it->get_int32().value;
    case bsoncxx::type::k_int64:  return it->get_int64().value;
    case bsoncxx::type::k_double: return static_cast<int64_t>(it->get_double().value);
    default:                      return 0;
    }
}
} // namespace

TEST_CASE("player_data: glaze BSON 编解码往返，读取忽略未知字段", "[unit][game][player_data]")
{
    PlayerData original{12, 3456};
    std::string bson;
    std::string err;
    REQUIRE(EncodePlayerDataBson(original, bson, err));
    REQUIRE(err.empty());
    REQUIRE(bson.size() > 8);

    // 往返（编码结果本身不含存储层字段，读取解码回相同结构）
    PlayerData decoded{};
    REQUIRE(DecodePlayerDataBson(bson, decoded, err));
    CHECK(decoded.level == 12);
    CHECK(decoded.exp == 3456);

    // 旧/新版本文档：多余字段（player_id/created_at/updated_at/future_field/_id）必须被忽略
    const std::string legacy = DocBytes(make_document(
        kvp("player_id", "1001"),
        kvp("level", bsoncxx::types::b_int32{5}),
        kvp("exp", bsoncxx::types::b_int64{99}),
        kvp("created_at", bsoncxx::types::b_int64{111}),
        kvp("updated_at", bsoncxx::types::b_int64{222}),
        kvp("future_field", "ignored")));
    PlayerData old{};
    REQUIRE(DecodePlayerDataBson(legacy, old, err));
    CHECK(old.level == 5);
    CHECK(old.exp == 99);

    // exp 以小整数（int32）存储的旧文档也能读
    const std::string small_exp = DocBytes(make_document(
        kvp("level", bsoncxx::types::b_int32{7}),
        kvp("exp", bsoncxx::types::b_int32{42})));
    PlayerData small{};
    REQUIRE(DecodePlayerDataBson(small_exp, small, err));
    CHECK(small.level == 7);
    CHECK(small.exp == 42);

    // 缺字段：缺失字段保留结构体默认值（level=1, exp=0）
    const std::string level_only = DocBytes(make_document(kvp("level", bsoncxx::types::b_int32{3})));
    PlayerData partial{};
    REQUIRE(DecodePlayerDataBson(level_only, partial, err));
    CHECK(partial.level == 3);
    CHECK(partial.exp == 0);
}

TEST_CASE("player_data: 非法/损坏存档拒绝而不是回落默认值", "[unit][game][player_data]")
{
    std::string err;
    PlayerData out{};

    // 空 / 垃圾字节
    REQUIRE_FALSE(DecodePlayerDataBson(std::string{}, out, err));
    REQUIRE_FALSE(err.empty());
    err.clear();
    REQUIRE_FALSE(DecodePlayerDataBson(std::string("\x05\x00\x00\x00garbage", 12), out, err));
    REQUIRE_FALSE(err.empty());

    // 文档本身合法但字段越界：level=0 / exp<0 必须拒绝（避免损坏数据被默认值覆盖）
    err.clear();
    const std::string bad_level = DocBytes(make_document(kvp("level", bsoncxx::types::b_int32{0})));
    REQUIRE_FALSE(DecodePlayerDataBson(bad_level, out, err));
    REQUIRE(err.find("invalid level") != std::string::npos);

    err.clear();
    const std::string bad_exp = DocBytes(make_document(
        kvp("level", bsoncxx::types::b_int32{1}),
        kvp("exp", bsoncxx::types::b_int64{-5})));
    REQUIRE_FALSE(DecodePlayerDataBson(bad_exp, out, err));
    REQUIRE(err.find("invalid exp") != std::string::npos);
}

TEST_CASE("player_data: diff-only 更新只包含变化字段，无变化为空", "[unit][game][player_data]")
{
    const PlayerData baseline{12, 3456};
    std::string bson;
    bool changed = true;
    std::string err;

    // 完全一致：changed=false、不产生任何 $set 字段（调用方据此完全不访问 Mongo）
    REQUIRE(BuildPlayerDataSetPatch(baseline, baseline, bson, changed, err));
    CHECK_FALSE(changed);
    CHECK(bson.empty());

    // 只改 level：$set 里只有 level（没有 exp，也没有存储层字段）
    const PlayerData level_changed{13, 3456};
    REQUIRE(BuildPlayerDataSetPatch(level_changed, baseline, bson, changed, err));
    REQUIRE(changed);
    {
        REQUIRE(bson.size() > 8);
        const bsoncxx::document::view view(reinterpret_cast<const std::uint8_t*>(bson.data()), bson.size());
        bool found = false;
        CHECK(FindInt(view, "level", found) == 13);
        CHECK(found);
        FindInt(view, "exp", found);
        CHECK_FALSE(found);
        FindInt(view, "updated_at", found);
        CHECK_FALSE(found); // 诊断辅助不含 updated_at；生产写入由 store 追加
        size_t count = 0;
        for (const auto& element : view)
        {
            (void)element;
            ++count;
        }
        CHECK(count == 1);
    }

    // 只改 exp：$set 里只有 exp
    const PlayerData exp_changed{12, 9999};
    REQUIRE(BuildPlayerDataSetPatch(exp_changed, baseline, bson, changed, err));
    REQUIRE(changed);
    {
        const bsoncxx::document::view view(reinterpret_cast<const std::uint8_t*>(bson.data()), bson.size());
        bool found = false;
        CHECK(FindInt(view, "exp", found) == 9999);
        CHECK(found);
        FindInt(view, "level", found);
        CHECK_FALSE(found);
    }

    // 两个字段都变：都进入 $set
    const PlayerData both{20, 12345};
    REQUIRE(BuildPlayerDataSetPatch(both, baseline, bson, changed, err));
    REQUIRE(changed);
    {
        const bsoncxx::document::view view(reinterpret_cast<const std::uint8_t*>(bson.data()), bson.size());
        bool found = false;
        CHECK(FindInt(view, "level", found) == 20);
        CHECK(found);
        CHECK(FindInt(view, "exp", found) == 12345);
        CHECK(found);
    }

    // 顶层变化字段名（按声明顺序）
    CHECK(ChangedPlayerDataFields(baseline, baseline).empty());
    CHECK(ChangedPlayerDataFields(level_changed, baseline) == std::vector<std::string>{"level"});
    CHECK(ChangedPlayerDataFields(exp_changed, baseline) == std::vector<std::string>{"exp"});
    CHECK(ChangedPlayerDataFields(both, baseline) == (std::vector<std::string>{"level", "exp"}));
}

TEST_CASE("player_data: 内存态 Dirty/Commit 与基线隔离", "[unit][game][player_data]")
{
    PlayerDataState state;
    state.CreateDefault();
    CHECK_FALSE(state.Dirty());
    CHECK(state.Current().level == 1);
    CHECK(state.Current().exp == 0);

    state.Mutable().level = 5;
    CHECK(state.Dirty()); // 修改 current 自动检测，无需手工置脏
    CHECK(state.Baseline().level == 1);
    state.Commit();
    CHECK_FALSE(state.Dirty());
    CHECK(state.Baseline().level == 5);

    // 从存档恢复：current 与 baseline 都等于存档值
    state.LoadPersisted(PlayerData{12, 100});
    CHECK_FALSE(state.Dirty());
    state.Mutable().exp = 250;
    CHECK(state.Dirty());
    CHECK(state.Baseline().exp == 100);
    state.Commit();
    CHECK_FALSE(state.Dirty());
    CHECK(state.Baseline().exp == 250);
}

TEST_CASE("player_data: 与基线一致时 SavePatch 不触碰 Mongo", "[unit][game][player_data]")
{
    // 未初始化 Mongo 也应成功返回 changed=false：证明“没变化不写库”发生在访问 Mongo 之前。
    MongoPlayerDataStore store;
    const PlayerData baseline{12, 3456};
    PlayerDataResult result;
    bool called = false;
    store.SavePatch(1001, baseline, baseline, false,
        [&](const PlayerDataResult& r) {
            called = true;
            result = r;
        });
    REQUIRE(called);
    CHECK(result.code == 0);
    CHECK_FALSE(result.changed);
    CHECK_FALSE(result.created);
    CHECK(result.level == 12);
    CHECK(result.exp == 3456);
}
