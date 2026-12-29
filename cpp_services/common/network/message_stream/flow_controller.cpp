module;

#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <cstdint>
#include <atomic>
#include <memory>
#include <cstddef>
#include <string>
#include <deque>
#include <chrono>
#include <vector>
#include <ikcp.h>
module gb.net.stream;
import gb.base.buffer;
import gb.base.define;
import gb.base.misc;
import gb.net.base;
namespace gb
{

 FlowController::FlowController(bool read_no_limit, int read_quota, bool write_no_limit, int write_quota) 
	 : _read_no_limit(read_no_limit)
	 , _read_quota(read_quota)
	 , _write_no_limit(write_no_limit)
	 , _write_quota(write_quota)
{
}

 FlowController::~FlowController()
{
}


void FlowController::reset_read_quota(bool read_no_limit, int quota)
{
    _read_no_limit = read_no_limit;
    _read_quota.store(quota);
}

void FlowController::pause_read()
{
    if (_read_paused)
        return;
    // 保存原配额配置，暂停期间 recharge 无效、acquire 恒失败
    _saved_read_no_limit = _read_no_limit;
    _saved_read_quota    = _read_quota.load();
    _read_paused         = true;
    _read_no_limit       = false;
    _read_quota.store(0);
}

void FlowController::resume_read()
{
    if (!_read_paused)
        return;
    _read_paused      = false;
    _read_no_limit    = _saved_read_no_limit;
    _read_quota.store(_saved_read_quota);
}

bool FlowController::is_read_paused() const
{
    return _read_paused;
}


void FlowController::recharge_read_quota(int quota)
{
    if (_read_no_limit || _read_paused)
        return;

    int old_quota = _read_quota.load();
    int new_quota = old_quota > 0 ? quota : old_quota + quota;

    while (atomic_comp_swap(&_read_quota, new_quota, old_quota) != old_quota)
    {
        old_quota = _read_quota.load();
        new_quota = old_quota > 0 ? quota : old_quota + quota;
    }

}

void FlowController::reset_write_quota(bool write_no_limit, int quota)
{
    _write_no_limit = write_no_limit;
    _write_quota.store(quota);
}


void FlowController::recharge_write_quota(int quota)
{
    if (_write_no_limit)
        return;

    int old_quota = _write_quota.load();
    int new_quota = old_quota > 0 ? quota : old_quota + quota;
	while (atomic_comp_swap(&_write_quota, new_quota, old_quota) != old_quota)
	{
		old_quota = _write_quota;
		new_quota = old_quota > 0 ? quota : old_quota + quota;
	}

}

bool FlowController::has_read_quota() const
{
    return _read_no_limit || _read_quota.load() > 0;
}

bool FlowController::has_write_quota() const
{
    return _write_no_limit || _write_quota.load() > 0;
}

int FlowController::acquire_read_quota(int quota)
{
    if (_read_no_limit)
            return 1;
    if (_read_paused)
        return 0;
    int old_quota = _read_quota.load();
    int new_quota = old_quota > 0 ? old_quota - quota : old_quota - 1;

	while (atomic_comp_swap(&_read_quota, new_quota, old_quota) != old_quota)
	{
		old_quota = _read_quota.load();
		new_quota = old_quota > 0 ? old_quota - quota : old_quota - 1;
	}
	return old_quota;
}

int FlowController::acquire_write_quota(int quota)
{
    if (_write_no_limit)
            return 1;

	int old_quota = _write_quota.load();
	int new_quota = old_quota > 0 ? old_quota - quota : old_quota - 1;
	
    while (atomic_comp_swap(&_write_quota, new_quota, old_quota) != old_quota)
	{
		old_quota = _write_quota.load();
		new_quota = old_quota > 0 ? old_quota - quota : old_quota - 1;
	}
	return old_quota;
}

}
