#include "SceneApp.h"
#include "log/log.h"

int main(int argc, char* argv[])
{
    SceneApp app(argc, argv);
    if (app.Init() != 0)
    {
        gb::log::Error(std::source_location::current(), "scene_server: Init failed, exit");
        return 1;
    }
    app.Run();
    return 0;
}
