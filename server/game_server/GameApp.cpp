#include "GameApp.h"

GameApp::GameApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
}

int GameApp::OnServerInit()
{
    LOG_INFO("GameServer::OnServerInit");
    return 0;
}
