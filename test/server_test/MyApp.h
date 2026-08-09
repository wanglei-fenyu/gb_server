#pragma once
#include "app/app.h"
#include "worker/worker.h"
#include "log/log.h"
#include "network/io/server.h"
#define  SERVER_APP true

/// ping-pong 压测配置（--bench <seconds> 启用）
struct BenchConfig
{
    bool enabled = false;  ///< 压测模式：2 个纯队列 worker，不启动网络
    int  seconds = 0;      ///< 压测时长（秒）
    int  batch   = 1;      ///< 在飞消息批大小（摊销跨线程唤醒开销）
};
struct NormalWorkerLogic : public gb::IWorkerLogic
{
	virtual int OnStartup();
	virtual int OnUpdate(float elapsed);
	virtual int OnTick(float elapsed);
	virtual int OnCleanup();

};
class MyApp :public App
{
public:
    MyApp(int argc, char* argv[]);
    ~MyApp(){};

protected:
	virtual int OnInit();
	virtual int OnStartup();
	virtual int OnUpdate(float);
	virtual int OnTick(float);
	virtual int OnCleanup();
    virtual int OnUnInit();

private:
    void init_http();

private:
    std::thread http_thread;
    //gb::http::HttpServerPtr http_server;

    std::unique_ptr<gb::Server> server_;

    /// 压测配置与 worker 对
    BenchConfig                bench_config_;
    std::shared_ptr<gb::Worker> bench_w0_;
    std::shared_ptr<gb::Worker> bench_w1_;

    /// 全链路 echo 压测时长（秒，0 = 关闭）：正常网络模式 + MT_EchoBench echo 回发
    int echobench_sec_ = 0;

};

