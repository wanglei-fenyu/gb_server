// db_owner.go — 玩家 → db 实例的 rendezvous（HRW）归属算法。
//
// 与 C++ cpp_services/contracts/contracts-db_owner.cppm（gb::contracts::RankDbOwners /
// SelectDbOwner）逐位一致；固定向量见 db_owner_test.go 与
// tests/unit/contracts/db_owner_test.cpp：
//
//	SplitMix64(x):
//	  x += 0x9e3779b97f4a7c15
//	  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9
//	  x = (x ^ (x >> 27)) * 0x94d049bb133111eb
//	  x ^= x >> 31
//	score = SplitMix64(player_id ^ (0x9e3779b97f4a7c15 * uint64(instance_id)))
//
// 候选按 score 降序排序，score 相同取较小实例号；只接受 instance_id > 0。
// 采用 rendezvous hash 而不是 % N：db 实例增减时只迁移约 1/N 的玩家。
// 本文件只做纯计算；在线实例列表由 dbDirectory 从 etcd 维护。
package login

import "sort"

const (
	dbOwnerMix1 = uint64(0x9e3779b97f4a7c15)
	dbOwnerMix2 = uint64(0xbf58476d1ce4e5b9)
	dbOwnerMix3 = uint64(0x94d049bb133111eb)
)

// dbOwnerSplitMix64 对应 C++ DbOwnerSplitMix64；uint64 运算自然回绕。
func dbOwnerSplitMix64(x uint64) uint64 {
	x += dbOwnerMix1
	x = (x ^ (x >> 30)) * dbOwnerMix2
	x = (x ^ (x >> 27)) * dbOwnerMix3
	return x ^ (x >> 31)
}

// dbOwnerScore 对应 C++ DbOwnerScore：玩家与某 db 实例的归属分数。
func dbOwnerScore(playerID uint64, instanceID int) uint64 {
	return dbOwnerSplitMix64(playerID ^ (dbOwnerMix1 * uint64(instanceID)))
}

type dbOwnerCandidate struct {
	instance int
	score    uint64
}

// rankDbOwnerCandidates 对已算好分数的候选排序：score 降序、同分实例号升序，
// 忽略 instance <= 0 的非法项并去重。
func rankDbOwnerCandidates(candidates []dbOwnerCandidate) []int {
	ranked := make([]dbOwnerCandidate, 0, len(candidates))
	for _, c := range candidates {
		if c.instance > 0 {
			ranked = append(ranked, c)
		}
	}
	sort.SliceStable(ranked, func(i, j int) bool {
		if ranked[i].score != ranked[j].score {
			return ranked[i].score > ranked[j].score
		}
		return ranked[i].instance < ranked[j].instance
	})
	out := make([]int, 0, len(ranked))
	for _, c := range ranked {
		if len(out) == 0 || out[len(out)-1] != c.instance {
			out = append(out, c.instance)
		}
	}
	return out
}

// rankDbOwners 返回 playerID 的 db 候选实例顺序（首个为当前 owner）。
func rankDbOwners(playerID uint64, instanceIDs []int) []int {
	candidates := make([]dbOwnerCandidate, 0, len(instanceIDs))
	for _, id := range instanceIDs {
		if id <= 0 {
			continue
		}
		candidates = append(candidates, dbOwnerCandidate{
			instance: id,
			score:    dbOwnerScore(playerID, id),
		})
	}
	return rankDbOwnerCandidates(candidates)
}

// selectDbOwner 返回当前 owner；没有合法实例时返回 0。
func selectDbOwner(playerID uint64, instanceIDs []int) int {
	ranked := rankDbOwners(playerID, instanceIDs)
	if len(ranked) == 0 {
		return 0
	}
	return ranked[0]
}
