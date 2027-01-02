// ============================================================================
// cpp_services/server/game/core/data/player_data_sessions.cpp — 玩家数据缓存/写队列状态机
//
// 归属 gb.server.game.core（模块实现单元）。状态只在所属 Worker 线程访问；存储回调
// 通过 PostProvider 投回该线程后再改状态/回包，因此不需要锁。单测注入同步 Post 与
// fake store，手动控制 Load/SavePatch 的完成顺序。
// ============================================================================
module;
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
module gb.server.game.core;
namespace gb::game
{

namespace
{

constexpr const char* kStaleMessage            = "stale player data session";
constexpr const char* kStoreUnavailableMessage = "player data store unavailable";
constexpr const char* kStoreErrorMessage       = "mongodb error";

std::string StoreErrorMessage(const std::string& message)
{
    return message.empty() ? std::string(kStoreErrorMessage) : message;
}

} // namespace

struct PlayerDataSessions::Impl : std::enable_shared_from_this<PlayerDataSessions::Impl>
{
    struct PendingSet
    {
        uint64_t epoch{0};
        uint64_t generation{0};
        uint64_t version{0};
        int      level{1};
        int64_t  exp{0};
        SetDone  done;
    };

    struct LoadOp
    {
        bool      is_set{false};
        GetDone   get;
        PendingSet set;
    };

    struct Slot
    {
        bool            has_entry{false};
        PlayerDataEntry entry;

        // 当前 epoch 的加载：load_started=true 表示已发出 Load；若旧代次写仍在途则先挂起。
        bool                    loading{false};
        bool                    load_started{false};
        uint64_t                load_epoch{0};
        uint64_t                load_generation{0};
        std::vector<LoadOp>     load_ops;

        // 写串行化：saving=true 时最多一个 SavePatch 在途；save_requests 是本次保存覆盖的请求。
        // 条目被淘汰/换 epoch 后仍保留 saving/save_* 作为闸门，直到存储回调到达。
        bool                    saving{false};
        uint64_t                save_generation{0};
        uint64_t                save_epoch{0};
        uint64_t                save_version{0};
        std::vector<PendingSet> save_requests;
        std::vector<PendingSet> pending;
    };

    std::shared_ptr<IPlayerDataStore>  store;
    PostProvider                       post_provider;
    std::unordered_map<uint64_t, Slot> slots;
    uint64_t                           next_generation{1};
    std::atomic<bool>                  alive{true};

    Post ResolvePost() const
    {
        return post_provider ? post_provider() : Post{};
    }

    static void FailSet(PendingSet& req, int code, const std::string& message)
    {
        if (req.done)
            req.done(code, message, 0, 0, false, false);
    }

    static void FailSets(std::vector<PendingSet>& reqs, int code, const std::string& message)
    {
        for (auto& req : reqs)
            FailSet(req, code, message);
        reqs.clear();
    }

    static void FailLoadOp(LoadOp& op, int code, const std::string& message)
    {
        if (op.is_set)
        {
            FailSet(op.set, code, message);
            return;
        }
        if (op.get)
            op.get(nullptr, code, message);
    }

    static void FailLoadOps(std::vector<LoadOp>& ops, int code, const std::string& message)
    {
        for (auto& op : ops)
            FailLoadOp(op, code, message);
        ops.clear();
    }

    /// 丢弃当前缓存与所有等待者；不取消已发出的存储 IO：
    /// 在途保存保留 saving 闸门，在途加载靠 generation 不匹配被忽略。
    static void DropEntry(Slot& slot)
    {
        FailLoadOps(slot.load_ops, kPlayerDataStale, kStaleMessage);
        slot.loading       = false;
        slot.load_started  = false;
        slot.load_epoch    = 0;
        slot.load_generation = 0;

        FailSets(slot.save_requests, kPlayerDataStale, kStaleMessage);
        FailSets(slot.pending, kPlayerDataStale, kStaleMessage);
        slot.has_entry = false;
        slot.entry     = PlayerDataEntry{};
    }

    static bool SlotEmpty(const Slot& slot)
    {
        return !slot.has_entry && !slot.loading && !slot.saving && slot.pending.empty() &&
               slot.load_ops.empty() && slot.save_requests.empty();
    }

    void MaybeErase(uint64_t player_id)
    {
        const auto it = slots.find(player_id);
        if (it != slots.end() && SlotEmpty(it->second))
            slots.erase(it);
    }

    void BeginLoad(Slot& slot, uint64_t epoch)
    {
        DropEntry(slot);
        slot.has_entry            = true;
        slot.entry.epoch          = epoch;
        slot.entry.generation     = next_generation++;
        slot.entry.write_version  = 0;
        slot.entry.exists         = false;
        slot.loading              = true;
        slot.load_started         = false;
        slot.load_epoch           = epoch;
        slot.load_generation      = slot.entry.generation;
    }

    void StartLoadIfReady(Slot& slot, uint64_t player_id)
    {
        if (!slot.loading || slot.load_started || slot.saving)
            return;
        if (!store)
        {
            // 没有存储实现：立即让等待者失败，不保留占位条目（后续请求可重试）。
            std::vector<LoadOp> ops = std::move(slot.load_ops);
            slot.load_ops.clear();
            slot.loading      = false;
            slot.load_started = false;
            slot.has_entry    = false;
            slot.entry        = PlayerDataEntry{};
            FailLoadOps(ops, kPlayerDataStoreUnavailable, kStoreUnavailableMessage);
            return;
        }
        slot.load_started = true;
        const uint64_t generation = slot.load_generation;
        const uint64_t epoch      = slot.load_epoch;
        Post           post       = ResolvePost();
        auto           self       = shared_from_this();
        store->Load(player_id,
            [self, player_id, generation, epoch, post = std::move(post)](const PlayerDataResult& r) {
                auto deliver = [self, player_id, generation, epoch, r]() {
                    self->OnLoadDone(player_id, generation, epoch, r);
                };
                if (post)
                    post(std::move(deliver));
                else
                    deliver();
            });
    }

    void OnLoadDone(uint64_t player_id, uint64_t generation, uint64_t epoch,
                    const PlayerDataResult& r)
    {
        if (!alive.load(std::memory_order_acquire))
            return;
        auto it = slots.find(player_id);
        if (it == slots.end())
            return;
        Slot& slot = it->second;
        if (!slot.loading || !slot.has_entry || slot.load_generation != generation ||
            slot.entry.generation != generation || slot.load_epoch != epoch ||
            slot.entry.epoch != epoch)
        {
            // 已被新 epoch/淘汰取代；旧等待者已在 DropEntry 里按 Stale 回错。
            return;
        }
        slot.load_started = false;
        std::vector<LoadOp> ops = std::move(slot.load_ops);
        slot.load_ops.clear();

        const bool ok = (r.code == 0);
        if (ok)
        {
            slot.loading      = false;
            slot.entry.exists = r.exists;
            if (r.exists)
                slot.entry.state.LoadPersisted(PlayerData{r.level, r.exp});
            else
                slot.entry.state.CreateDefault();
        }
        else
        {
            // 加载失败不保留占位条目：下一次请求重新拉存档。
            slot.loading   = false;
            slot.has_entry = false;
            slot.entry     = PlayerDataEntry{};
        }

        for (auto& op : ops)
        {
            if (ok)
            {
                const auto cur = slots.find(player_id);
                if (cur != slots.end() && cur->second.has_entry &&
                    cur->second.entry.generation == generation && cur->second.entry.epoch == epoch)
                {
                    Slot& live = cur->second;
                    if (op.is_set)
                    {
                        EnqueueSet(live, player_id, std::move(op.set));
                    }
                    else if (op.get)
                    {
                        op.get(&live.entry, 0, "");
                    }
                    continue;
                }
            }
            FailLoadOp(op, ok ? kPlayerDataStale : kPlayerDataStoreError,
                       ok ? kStaleMessage : StoreErrorMessage(r.message));
        }
        MaybeErase(player_id);
    }

    void EnqueueSet(Slot& slot, uint64_t player_id, PendingSet req)
    {
        if (!slot.has_entry || slot.loading || slot.entry.epoch != req.epoch ||
            slot.entry.generation != req.generation)
        {
            FailSet(req, kPlayerDataStale, kStaleMessage);
            return;
        }
        req.version = ++slot.entry.write_version;
        // 先更新期望值：同一玩家的后续 Get 立刻看到已接受的最新写入；落库由单写者串行完成，
        // 失败时回退到基线。请求自己的 level/exp 原样保留用于回包。
        slot.entry.state.Mutable() = PlayerData{req.level, req.exp};
        slot.pending.push_back(std::move(req));
        if (!slot.saving)
            StartSave(slot, player_id);
    }

    void StartSave(Slot& slot, uint64_t player_id)
    {
        if (slot.saving || slot.pending.empty() || !slot.has_entry || slot.loading)
            return;
        if (!store)
        {
            std::vector<PendingSet> reqs = std::move(slot.pending);
            slot.pending.clear();
            FailSets(reqs, kPlayerDataStoreUnavailable, kStoreUnavailableMessage);
            return;
        }

        // 合并：本批所有排队请求只触发一次保存，落库内容取最新期望值（最后一条）。
        std::vector<PendingSet> covered = std::move(slot.pending);
        slot.pending.clear();
        const PendingSet& last   = covered.back();
        const PlayerData  target{last.level, last.exp};
        // 失败回退基线后重新启动保存时，current 需要重新指向本批最新期望值。
        slot.entry.state.Mutable() = target;
        const PlayerData baseline = slot.entry.state.Baseline();
        const bool       force    = !slot.entry.exists;

        slot.saving          = true;
        slot.save_generation = slot.entry.generation;
        slot.save_epoch      = slot.entry.epoch;
        slot.save_version    = last.version;
        slot.save_requests   = std::move(covered);

        Post           post       = ResolvePost();
        auto           self       = shared_from_this();
        const uint64_t generation = slot.save_generation;
        const uint64_t epoch      = slot.save_epoch;
        const uint64_t version    = slot.save_version;
        store->SavePatch(player_id, target, baseline, force,
            [self, player_id, generation, epoch, version, target, post = std::move(post)](
                const PlayerDataResult& r) {
                auto deliver = [self, player_id, generation, epoch, version, target, r]() {
                    self->OnSaveDone(player_id, generation, epoch, version, target, r);
                };
                if (post)
                    post(std::move(deliver));
                else
                    deliver();
            });
    }

    void OnSaveDone(uint64_t player_id, uint64_t generation, uint64_t epoch, uint64_t version,
                    const PlayerData& target, const PlayerDataResult& r)
    {
        if (!alive.load(std::memory_order_acquire))
            return;
        auto it = slots.find(player_id);
        if (it == slots.end())
            return;
        Slot& slot = it->second;
        if (!slot.saving || slot.save_generation != generation || slot.save_epoch != epoch ||
            slot.save_version != version)
            return;

        slot.saving = false;
        std::vector<PendingSet> requests = std::move(slot.save_requests);
        slot.save_requests.clear();

        const bool matches = slot.has_entry && !slot.loading && slot.entry.generation == generation &&
                             slot.entry.epoch == epoch;
        if (matches)
        {
            if (r.code == 0)
            {
                // 只推进基线到本次成功落库的快照；current 保持最新期望值（可能已有新 Set 排队）。
                slot.entry.state.CommitSaved(target);
                slot.entry.exists = true;
                for (auto& req : requests)
                {
                    if (req.done)
                        req.done(0, "", req.level, req.exp, r.created, r.changed);
                }
            }
            else
            {
                // 失败：本批请求逐个报存储错误，内存态回退到最后一次成功基线；
                // 排队中的更新请求继续尝试（StartSave 会把 current 拉回最新期望值）。
                slot.entry.state.Rollback();
                const std::string message = StoreErrorMessage(r.message);
                for (auto& req : requests)
                {
                    if (req.done)
                        req.done(kPlayerDataStoreError, message, 0, 0, false, false);
                }
            }
        }
        else
        {
            // 条目已被淘汰/换 epoch：本次结果绝不落到新缓存；尚未回错的请求按 Stale 结束。
            FailSets(requests, kPlayerDataStale, kStaleMessage);
        }

        // 继续推进：先放行因旧代次写被挂起的加载，否则继续处理当前条目的排队写入。
        if (slot.loading && !slot.load_started && !slot.saving)
            StartLoadIfReady(slot, player_id);
        else if (slot.has_entry && !slot.loading && !slot.saving && !slot.pending.empty())
            StartSave(slot, player_id);
        MaybeErase(player_id);
    }

    void Get(uint64_t player_id, uint64_t epoch, GetDone done)
    {
        auto it = slots.find(player_id);
        if (it == slots.end())
        {
            Slot& slot = slots[player_id];
            BeginLoad(slot, epoch);
            slot.load_ops.push_back(LoadOp{.is_set = false, .get = std::move(done)});
            StartLoadIfReady(slot, player_id);
            return;
        }
        Slot& slot = it->second;
        if (slot.loading)
        {
            if (slot.load_epoch == epoch)
            {
                slot.load_ops.push_back(LoadOp{.is_set = false, .get = std::move(done)});
                return;
            }
            if (slot.load_epoch > epoch)
            {
                done(nullptr, kPlayerDataStale, kStaleMessage);
                return;
            }
            BeginLoad(slot, epoch);
            slot.load_ops.push_back(LoadOp{.is_set = false, .get = std::move(done)});
            StartLoadIfReady(slot, player_id);
            return;
        }
        if (slot.has_entry)
        {
            if (slot.entry.epoch == epoch)
            {
                done(&slot.entry, 0, "");
                return;
            }
            if (slot.entry.epoch > epoch)
            {
                done(nullptr, kPlayerDataStale, kStaleMessage);
                return;
            }
        }
        // 无缓存或缓存属于更旧 epoch：重建（若旧代次写在途，加载会等它结束后再发）。
        BeginLoad(slot, epoch);
        slot.load_ops.push_back(LoadOp{.is_set = false, .get = std::move(done)});
        StartLoadIfReady(slot, player_id);
    }

    void Set(uint64_t player_id, uint64_t epoch, int level, int64_t exp, SetDone done)
    {
        PendingSet req;
        req.epoch = epoch;
        req.level = level;
        req.exp   = exp;
        req.done  = std::move(done);

        auto it = slots.find(player_id);
        if (it == slots.end())
        {
            Slot& slot = slots[player_id];
            BeginLoad(slot, epoch);
            req.generation = slot.load_generation;
            slot.load_ops.push_back(LoadOp{.is_set = true, .set = std::move(req)});
            StartLoadIfReady(slot, player_id);
            return;
        }
        Slot& slot = it->second;
        if (slot.loading)
        {
            if (slot.load_epoch == epoch)
            {
                req.generation = slot.load_generation;
                slot.load_ops.push_back(LoadOp{.is_set = true, .set = std::move(req)});
                return;
            }
            if (slot.load_epoch > epoch)
            {
                FailSet(req, kPlayerDataStale, kStaleMessage);
                return;
            }
            BeginLoad(slot, epoch);
            req.generation = slot.load_generation;
            slot.load_ops.push_back(LoadOp{.is_set = true, .set = std::move(req)});
            StartLoadIfReady(slot, player_id);
            return;
        }
        if (slot.has_entry)
        {
            if (slot.entry.epoch == epoch)
            {
                req.generation = slot.entry.generation;
                EnqueueSet(slot, player_id, std::move(req));
                return;
            }
            if (slot.entry.epoch > epoch)
            {
                FailSet(req, kPlayerDataStale, kStaleMessage);
                return;
            }
        }
        BeginLoad(slot, epoch);
        req.generation = slot.load_generation;
        slot.load_ops.push_back(LoadOp{.is_set = true, .set = std::move(req)});
        StartLoadIfReady(slot, player_id);
    }

    bool Evict(uint64_t player_id, uint64_t epoch)
    {
        auto it = slots.find(player_id);
        if (it == slots.end())
            return false;
        Slot& slot = it->second;
        if (!slot.has_entry)
        {
            MaybeErase(player_id);
            return false;
        }
        if (epoch != 0 && slot.entry.epoch != epoch)
            return false; // 不淘汰更新（或不同）epoch 的缓存
        DropEntry(slot);
        MaybeErase(player_id);
        return true;
    }

    void Clear()
    {
        for (auto& [player_id, slot] : slots)
        {
            (void)player_id;
            DropEntry(slot);
        }
        slots.clear();
    }

    std::size_t Size() const
    {
        std::size_t count = 0;
        for (const auto& [player_id, slot] : slots)
        {
            (void)player_id;
            if (slot.has_entry)
                ++count;
        }
        return count;
    }

    const PlayerDataEntry* Peek(uint64_t player_id) const
    {
        const auto it = slots.find(player_id);
        if (it == slots.end() || !it->second.has_entry)
            return nullptr;
        return &it->second.entry;
    }

    bool SaveInFlight(uint64_t player_id) const
    {
        const auto it = slots.find(player_id);
        return it != slots.end() && it->second.saving;
    }
};

PlayerDataSessions::PlayerDataSessions(std::shared_ptr<IPlayerDataStore> store, PostProvider post)
{
    impl_                = std::make_shared<Impl>();
    impl_->store         = std::move(store);
    impl_->post_provider = std::move(post);
}

PlayerDataSessions::~PlayerDataSessions()
{
    if (impl_)
        impl_->alive.store(false, std::memory_order_release);
}

void PlayerDataSessions::Get(uint64_t player_id, uint64_t epoch, GetDone done)
{
    if (!done || !impl_ || !impl_->alive.load(std::memory_order_acquire))
        return;
    impl_->Get(player_id, epoch, std::move(done));
}

void PlayerDataSessions::Set(uint64_t player_id, uint64_t epoch, int level, int64_t exp, SetDone done)
{
    if (!done || !impl_ || !impl_->alive.load(std::memory_order_acquire))
        return;
    impl_->Set(player_id, epoch, level, exp, std::move(done));
}

bool PlayerDataSessions::Evict(uint64_t player_id, uint64_t epoch)
{
    if (!impl_)
        return false;
    return impl_->Evict(player_id, epoch);
}

void PlayerDataSessions::Clear()
{
    if (impl_)
        impl_->Clear();
}

std::size_t PlayerDataSessions::Size() const
{
    return impl_ ? impl_->Size() : 0;
}

const PlayerDataEntry* PlayerDataSessions::Peek(uint64_t player_id) const
{
    return impl_ ? impl_->Peek(player_id) : nullptr;
}

bool PlayerDataSessions::SaveInFlight(uint64_t player_id) const
{
    return impl_ ? impl_->SaveInFlight(player_id) : false;
}

} // namespace gb::game
