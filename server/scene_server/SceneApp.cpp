#include "SceneApp.h"

SceneApp::SceneApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
}

int SceneApp::OnServerInit()
{
    LOG_INFO("SceneServer::OnServerInit");
    return 0;
}
