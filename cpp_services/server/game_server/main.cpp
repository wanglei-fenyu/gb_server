#include "gb_base_prelude.h"
import gb.base.log;

#include "GameApp.h"

int main(int argc, char* argv[])
{
    GameApp app(argc, argv);
    if (app.Init() != 0)
    {
        gb::log::Error(std::source_location::current(), "game_server: Init failed, exit");
        return 1;
    }
    app.Run();
    return 0;
}
