#include "GatewayApp.h"

GatewayApp::GatewayApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
}

int GatewayApp::OnServerInit()
{
    LOG_INFO("GatewayServer::OnServerInit");
    return 0;
}
