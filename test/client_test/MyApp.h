#pragma once
#include "app/app.h"
#include "network/io/client.h"
#include "network/manager/network_manager.h"
#include "worker/worker_logic_interface.h"
#include "echobench.h"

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
    void test_http();

private:
    //gb::http::HttpClientPtr     http_client;
    std::shared_ptr<gb::Client> client_;

    /// 全链路 echo 压测配置（--bench 系列参数）
    gb_echobench::BenchConfig bench_config_;

};