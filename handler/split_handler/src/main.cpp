#include "SplitHandler.hpp"
#include "core/handler/HandlerMain.hpp"

int main(int argc, char* argv[])
{
    return Core::Handler::runHandlerMain<Proxy::Handler::SplitHandler>(argc, argv, "SplitHandler");
}
