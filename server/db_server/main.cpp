#include "DbServer.h"

int main(int argc, char* argv[])
{
    DbServer app(argc, argv);
    app.Init();
    app.Run();
    return 0;
}
