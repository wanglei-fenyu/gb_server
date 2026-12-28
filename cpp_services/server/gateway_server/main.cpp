#include "GatewayApp.h"
#include "log/log.h"

int main(int argc, char* argv[])
{
    GatewayApp app(argc, argv);
    if (app.Init() != 0)
    {
        LOG_ERROR("gateway_server: Init failed, exit");
        return 1;
    }
    app.Run();
    return 0;
}
