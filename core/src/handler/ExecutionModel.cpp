#include "core/handler/ExecutionModel.hpp"
#include "backend/IConfig.hpp"
#include "core/serialization/TypeTraits.hpp"
#include <string>

namespace Core::Handler {

ExecutionModel parseExecutionModel(const ::Backend::IConfig& config)
{
    std::string modelStr = config.getOr<std::string>("execution.model", config.getOr<std::string>("execution_model", "dedicated"));
    auto strategyType = Core::Serialization::toEnum<ExecutionStrategyType>(modelStr).value_or(ExecutionStrategyType::Dedicated);

    if (strategyType == ExecutionStrategyType::Simple) {
        return SimpleModel { };
    }
    if (strategyType == ExecutionStrategyType::Sequential) {
        return SequentialModel { };
    }
    if (strategyType == ExecutionStrategyType::ThreadPool) {
        std::size_t poolSize = static_cast<std::size_t>(config.getOr<int>("execution.pool_size", config.getOr<int>("execution.threads", 0)));
        bool strictFifo = config.getOr<bool>("execution.strict_fifo", true);
        bool serializeHandlerAccess = config.getOr<bool>("execution.serialize_handler_access", false);
        return ThreadPoolModel {
            .poolSize = poolSize,
            .strictFifo = strictFifo,
            .serializeHandlerAccess = serializeHandlerAccess
        };
    }

    bool serializeHandlerAccess = config.getOr<bool>("execution.serialize_handler_access", false);
    return DedicatedThreadModel { .serializeHandlerAccess = serializeHandlerAccess };
}

} // namespace Core::Handler
