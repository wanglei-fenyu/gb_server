#include "GameApp.h"
#include "log/log.h"

int main(int argc, char* argv[])
{
    GameApp app(argc, argv);
    if (app.Init() != 0)
    {
        LOG_ERROR("game_server: Init failed, exit");
        return 1;
    }
    app.Run();
    return 0;
}
