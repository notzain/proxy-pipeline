#include "RouteHandler.hpp"
#include "core/handler/HandlerMain.hpp"

int main(int argc, char* argv[])
{
    return Core::Handler::runHandlerMain<Proxy::Handler::RouteHandler>(argc, argv, "RouteHandler");
}
