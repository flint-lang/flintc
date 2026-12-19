#include "evaluator/evaluator.hpp"

#include "evaluator/value/bool_value.hpp"
#include "evaluator/value/char_value.hpp"
#include "evaluator/value/float_value.hpp"
#include "evaluator/value/int_value.hpp"
#include "evaluator/value/str_value.hpp"

Evaluator::Core::Result Evaluator::Core::Print::eval( //
    [[maybe_unused]] Parser &parser,                  //
    [[maybe_unused]] Env &env,                        //
    FunctionNode *const function,                     //
    std::vector<std::shared_ptr<Value>> args          //
) {
    ASSERT(args.size() == 1);
    const auto &arg = args.front();
    const std::string &param_type = function->parameters.front().type->to_string();
    switch (arg->get_variation()) {
        case Value::Variation::BOOL:
            std::cout << (arg->as<BoolValue>()->value ? "true" : "false");
            break;
        case Value::Variation::CHAR:
            std::cout << arg->as<CharValue>()->value;
            break;
        case Value::Variation::FLOAT:
            std::cout << arg->as<FloatValue>()->value.to_string();
            break;
        case Value::Variation::INT:
            if (param_type == "u8") {
                // Treat it as a char value
                const auto &value = arg->as<IntValue>()->value.to_uN<uint8_t>(arg->hash, arg->pos);
                if (!value.has_value()) {
                    return std::nullopt;
                }
                std::cout << std::string(1, value.value());
            } else {
                std::cout << arg->as<IntValue>()->value.to_string();
            }
            break;
        case Value::Variation::STR:
            std::cout << arg->as<StrValue>()->value;
            break;
        default:
            UNREACHABLE();
    }
    return std::vector<std::shared_ptr<Value>>{};
}
