#include "ScatterHandler.hpp"
#include "core/handler/HandlerMain.hpp"

int main(int argc, char* argv[])
{
    return Core::Handler::runHandlerMain<Proxy::Handler::ScatterHandler>(argc, argv, "ScatterHandler");
}
