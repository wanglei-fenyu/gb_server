#pragma once
#include "app/server_app.h"

class GameApp : public ServerApp
{
public:
    GameApp(int argc, char* argv[]);
    ~GameApp() override = default;

protected:
    int OnServerInit() override;
};
