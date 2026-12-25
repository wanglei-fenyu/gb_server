#pragma once
// 内置指标说明（# HELP）集中登记。
// 由 AdminServer 的 /metrics 端点在渲染前调用（幂等，仅首次执行登记）。
namespace gb::metrics
{

/// 为项目内置的全部 gb_* 指标设置 HELP 文本。
void RegisterBuiltinHelp();

} // namespace gb::metrics
