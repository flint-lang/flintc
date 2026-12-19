#include "evaluator/evaluator.hpp"

Evaluator::Core::Result Evaluator::Core::EnvModule::eval(     //
    [[maybe_unused]] Parser &parser,                          //
    [[maybe_unused]] Env &env,                                //
    [[maybe_unused]] FunctionNode *const function,            //
    [[maybe_unused]] std::vector<std::shared_ptr<Value>> args //
) {
    UNREACHABLE();
    return std::nullopt;
}
