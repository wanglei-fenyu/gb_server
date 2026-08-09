#pragma once
#include "app/app.h"
#include "worker/worker.h"
#include "log/log.h"
#include "network/io/server.h"
#define  SERVER_APP true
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

};

