#include "SceneApp.h"
#include "log/log.h"

int main(int argc, char* argv[])
{
    SceneApp app(argc, argv);
    if (app.Init() != 0)
    {
        LOG_ERROR("scene_server: Init failed, exit");
        return 1;
    }
    app.Run();
    return 0;
}
