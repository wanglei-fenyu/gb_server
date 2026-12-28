package appconst

import "testing"

func TestAppTypeValuesMatchCpp(t *testing.T) {
	want := map[string]int{
		"AppNone": 0, "AppDB": 1, "AppGame": 2, "AppScene": 3,
		"AppGateway": 4, "AppLogin": 5, "AppMail": 6, "AppChat": 7,
	}
	got := map[string]int{
		"AppNone": AppNone, "AppDB": AppDB, "AppGame": AppGame, "AppScene": AppScene,
		"AppGateway": AppGateway, "AppLogin": AppLogin, "AppMail": AppMail, "AppChat": AppChat,
	}
	for k, v := range want {
		if got[k] != v {
			t.Errorf("%s = %d, want %d (须与 C++ APP_TYPE 一致)", k, got[k], v)
		}
	}
	if AppMax != AppChat {
		t.Errorf("AppMax = %d, want AppChat = %d", AppMax, AppChat)
	}
	if AppMax != 7 {
		t.Errorf("AppMax = %d, want 7", AppMax)
	}
	// 连续枚举：数值直接作为端口分块槽位
	for i := AppNone; i <= AppMax; i++ {
		if i < 0 {
			t.Fatal("APP_TYPE 出现负数")
		}
	}
	if AppDB-AppNone != 1 || AppChat-AppMail != 1 {
		t.Error("APP_TYPE 枚举不连续")
	}
}
