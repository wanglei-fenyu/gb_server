// Package appconst 定义与 C++ common/app/types.h 的 APP_TYPE 枚举一致的常量。
// 数值直接作为 config.yml 端口分块槽位：port = port_bases[kind] + app_type * port_stride + (instance_id - 1)。
package appconst

const (
	AppNone    = 0
	AppDB      = 1
	AppGame    = 2
	AppScene   = 3
	AppGateway = 4
	AppLogin   = 5
	AppMail    = 6
	AppChat    = 7
	AppMax     = AppChat
)
