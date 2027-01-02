// db_owner_test.go — 锁住与 C++ contracts db_owner 相同的固定向量：
// tests/unit/contracts/db_owner_test.cpp（gb::contracts::RankDbOwners / SelectDbOwner）。
package login

import (
	"reflect"
	"testing"
)

func TestDbOwnerRankingVectors(t *testing.T) {
	cases := []struct {
		name       string
		playerID   uint64
		instances  []int
		wantRanked []int
		wantOwner  int
	}{
		{"player 1 single instance", 1, []int{1}, []int{1}, 1},
		{"player 1 ids 1,2,3", 1, []int{1, 2, 3}, []int{2, 1, 3}, 2},
		{"player 1 ids 1..5", 1, []int{1, 2, 3, 4, 5}, []int{2, 1, 5, 4, 3}, 2},
		{"player 123456789 ids 1..5", 123456789, []int{1, 2, 3, 4, 5}, []int{2, 1, 5, 4, 3}, 2},
		// 低 10 位为 0 的 Snowflake ID（与 C++ 侧同组样例）
		{"snowflake low zeros A", 132651755036083200, []int{1, 2, 3, 4, 5}, []int{3, 2, 1, 4, 5}, 3},
		{"snowflake low zeros B", 132651755036084224, []int{1, 2, 3, 4, 5}, []int{3, 1, 5, 4, 2}, 3},
		// 输入顺序无关；重复、0、负数实例被忽略
		{"duplicates and invalid ignored", 1, []int{5, 3, 2, 4, 1, 2, 0, -1}, []int{2, 1, 5, 4, 3}, 2},
		{"no instances", 1, nil, []int{}, 0},
		{"only invalid instances", 1, []int{0, -1}, []int{}, 0},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if got := rankDbOwners(tc.playerID, tc.instances); !reflect.DeepEqual(got, tc.wantRanked) {
				t.Errorf("rankDbOwners(%d, %v) = %v, want %v", tc.playerID, tc.instances, got, tc.wantRanked)
			}
			if got := selectDbOwner(tc.playerID, tc.instances); got != tc.wantOwner {
				t.Errorf("selectDbOwner(%d, %v) = %d, want %d", tc.playerID, tc.instances, got, tc.wantOwner)
			}
		})
	}
}

// 同分时取较小实例号（真实哈希几乎不会同分，这里直接用候选排序函数覆盖规则）。
func TestDbOwnerTieBreaksLowerInstance(t *testing.T) {
	got := rankDbOwnerCandidates([]dbOwnerCandidate{
		{instance: 3, score: 42},
		{instance: 1, score: 42},
		{instance: 2, score: 42},
		{instance: 0, score: 99},
		{instance: -1, score: 99},
		{instance: 2, score: 42},
	})
	want := []int{1, 2, 3}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("rankDbOwnerCandidates = %v, want %v", got, want)
	}
}
