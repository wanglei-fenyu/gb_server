#include "DbServer.h"
#include "log/log.h"

int main(int argc, char* argv[])
{
    DbServer app(argc, argv);
    if (app.Init() != 0)
    {
        gb::log::Error(std::source_location::current(), "db_server: Init failed, exit");
        return 1;
    }
    app.Run();
    return 0;
}
