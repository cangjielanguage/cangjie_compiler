// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file declares the OptionTable related classes.
 */

#ifndef CANGJIE_OPTION_OPTIONTABLE_H
#define CANGJIE_OPTION_OPTIONTABLE_H

#include <algorithm>
#include <array>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <vector>

#include "cangjie/Utils/Utils.h"

namespace Cangjie {
class Arg;
class OptionArgInstance;
class ArgList;

namespace Options {
enum class Kind : uint8_t {
    UNKNOWN = 0,
#define KIND(kind) kind,
#include "cangjie/Option/Options.inc"
#undef KIND
};

enum class Backend : uint8_t {
    UNKNOWN = 0,
#define BACKEND_DEF(backend) backend,
#include "cangjie/Option/Options.inc"
#undef BACKEND_DEF
    COUNT
};

enum class Group : uint8_t {
    UNKNOWN = 0,
#define GROUP_DEF(group) group,
#include "cangjie/Option/Options.inc"
#undef GROUP_DEF
    COUNT
};

enum class ID : uint16_t {
#define OPTION(NAME, ID, KIND, BACKENDS, GROUPS, ALIAS, FLAGS, HELPTEXT, OCCURRENCE) ID,
#include "cangjie/Option/Options.inc"
#undef OPTION
    COUNT
};

enum class Occurrence : uint16_t {
    UNKNOWN = 0,
#define OCCURRENCE(occurrence) occurrence,
#include "cangjie/Option/Options.inc"
#undef OCCURRENCE
};

enum class Visibility : uint8_t { VISIBLE, INVISIBLE };

enum class OptionType { GENERAL, EXPERIMENTAL };

// Copy the flags during constant evaluation. No initializer_list storage escapes the constructor.
template <typename T>
class OptionSet {
public:
    constexpr OptionSet(std::initializer_list<T> values)
    {
        for (auto value : values) {
            flags.at(static_cast<size_t>(value)) = true;
        }
    }

    constexpr bool Contains(T value) const
    {
        const auto index = static_cast<size_t>(value);
        return index < flags.size() && flags[index];
    }

private:
    std::array<bool, static_cast<size_t>(T::COUNT)> flags{};
};

// Strings in the option table refer to literals in Options.inc.
struct OptionValue {
    std::string_view value;
    std::string_view help;
    OptionSet<Backend> backends;
    OptionSet<Group> groups;

    bool Supports(Backend backend) const
    {
        return backends.Contains(Backend::ALL) || backends.Contains(backend);
    }
};

// Non-owning range over a named constexpr array of predefined values.
class OptionValues {
public:
    constexpr OptionValues() = default;

    template <size_t N>
    constexpr OptionValues(const OptionValue (&values)[N]) : first(values), last(values + N)
    {
    }

    template <size_t N>
    OptionValues(const OptionValue (&&)[N]) = delete;

    constexpr const OptionValue* begin() const
    {
        return first;
    }

    constexpr const OptionValue* end() const
    {
        return last;
    }

    constexpr bool empty() const
    {
        return first == last;
    }

private:
    const OptionValue* first = nullptr;
    const OptionValue* last = nullptr;
};

/**
 * @brief Get the pre-defined value list declared for the option @p id in Options.inc
 *        (the FLAGS slot of its OPTION entry).
 *
 * @param id The option ID.
 * @return The pre-defined value list, or an empty list if the option declares none.
 */
OptionValues GetPredefinedValues(ID id);
} // namespace options

/**
 * Option table to handle raw options information, parse arguments.
 */
class OptionTable {
public:
    /**
     * This struct is used to store all information in the definition of the OPTION, whose format is like:
     * OPTION(NAME, ID, KIND, GROUP, ALIAS, FLAGS, HELPTEXT).
     */
    struct OptionInfo {
        std::string_view name;
        Options::ID id{};
        Options::Kind kind{};
        Options::OptionSet<Options::Backend> backends;
        Options::OptionSet<Options::Group> groups;
        const char* alias{nullptr};
        Options::OptionValues values;
        Options::Occurrence occurrence;
        std::string_view help;
        Options::Visibility visible{};
        Options::OptionType optionType = Options::OptionType::GENERAL;

        Options::ID GetID() const
        {
            return id;
        }

        std::string GetAlias() const
        {
            if (alias == nullptr) {
                return "";
            }
            return std::string(alias);
        }

        Options::Kind GetKind() const
        {
            return kind;
        }

        bool BelongsGroup(Options::Group group) const
        {
            return groups.Contains(group);
        }

        bool BelongsToAnyOfGroup(const std::set<Options::Group>& targets) const
        {
            return std::any_of(targets.begin(), targets.end(), [this](auto group) { return BelongsGroup(group); });
        }

        bool BelongsToBackend(Options::Backend target) const
        {
            return backends.Contains(Options::Backend::ALL) || backends.Contains(target);
        }

        std::string GetName() const
        {
            return std::string{name};
        }

        Options::OptionValues GetOptionValues() const
        {
            return values;
        }

        Options::Occurrence GetOccurrenceType() const
        {
            return occurrence;
        }
    };

    explicit OptionTable(bool frontendMode) : frontendMode(frontendMode)
    {
    }

    /**
     * @brief Parse all arguments from raw arguments string. Including parsing files and separated options.
     */
    bool ParseArgs(const std::vector<std::string>& argsStrs, ArgList& argList);

    /**
     * @brief Print help text.
     */
    void Usage(Options::Backend backend, std::set<Options::Group> groups, bool showExperimental = false);

    enum class ArgType {
        FullyParsed,
        PartiallyParsed,
    };

    /**
     * @brief Option information table.
     */
    using InfoTable = std::array<OptionInfo, static_cast<size_t>(Options::ID::COUNT)>;
    static const InfoTable optionInfos;

private:
    const static int OPTION_WIDTH = 28; /**< The option total width. */
    const bool frontendMode = false;

    bool IsEnabled(const OptionInfo& info) const;

    /**
     * @brief A help function for parsing joined arguments.
     * The first element of return is argument name and the second element of return is argument value.
     * Joined argument '-joined-arg=value' has argument name '-joined-arg' and argument value 'value'.
     * For other type of arguments, argument name is itself, argument value is nullopt.
     */
    std::pair<std::string, std::optional<std::string>> ParseArgumentName(const std::string& argStr) const;

    /**
     * @brief A help method for ParseArgs. This argument parser only process an argument string without any
     * spaces in it. As a result, ParseOneArg accepts Flag kind and Joined kind Arguments, for example:
     * -xxx and -yyy=111.
     * In the case of Separated kind arguments, the argument is parsed partically. We have to get the next
     * argument to finish parsing a separated argument option.
     */
    std::optional<OptionArgInstance> ParseOptionArg(const std::string& argStr);

    /**
     * @brief A help method that sets value for an Arg object.
     * It returns nullopt if given value is invalid for the Arg.
     */
    std::optional<OptionArgInstance> SetArgValue(
        OptionArgInstance& arg, const std::string& value, bool isSeparatedOptionWithoutSpace) const;

    /**
     * @brief Consume one or more arguments to get a complete Arg object and insert into given ArgList.
     */
    bool ParseShortTermArgs(const std::vector<std::string>& argsStrs, size_t& idx, ArgList& argList);

    bool ParseSeparatedArgValue(OptionArgInstance& arg, const std::vector<std::string>& argsStrs, size_t& idx) const;

    bool ShouldArgumentBeRecognized(const std::string& argName, bool hasValue, const OptionTable::OptionInfo& i);

    void PrintInfo(const OptionInfo& info, Options::Backend backend, bool showExperimental) const;
};

enum class ArgInstanceType {
    Input,
    Option
};

class ArgInstance {
public:
    const ArgInstanceType argInstanceType;

    /**
     * The string what user actually input for this option.
     */
    std::string str;

    virtual ~ArgInstance() = default;

protected:
    ArgInstance(ArgInstanceType argInstanceType) : argInstanceType(argInstanceType)
    {
    }
};

class InputArgInstance : public ArgInstance {
public:
    /**
     * The value of input
     */
    const std::string value;

    InputArgInstance(const std::string& value) : ArgInstance(ArgInstanceType::Input), value(value)
    {
        str = value;
    }

    ~InputArgInstance() = default;
};

class OptionArgInstance : public ArgInstance {
public:
    /**
     * The metadata of the argument, i.e. which option the argument belongs to.
     */
    const OptionTable::OptionInfo& info;

    /**
     * The name of argument.
     */
    std::string name;

    OptionTable::ArgType argType = OptionTable::ArgType::PartiallyParsed;

    bool hasJoinedValue = false;

    /**
     * The argument of option. For options with no arguments, the value is empty.
     */
    std::string value;

    OptionArgInstance(const OptionTable::OptionInfo& info, const std::string& name, const std::string& value)
        : ArgInstance(ArgInstanceType::Option), info(info), name(name), value(value)
    {
    }

    OptionArgInstance(const OptionTable::OptionInfo& info, const std::string& name)
        : OptionArgInstance(info, name, "")
    {
    }

    ~OptionArgInstance() = default;
};

class ArgList {
public:
    std::vector<std::unique_ptr<ArgInstance>> args;

    ArgList()
    {
        args = std::vector<std::unique_ptr<ArgInstance>>();
    }

    ~ArgList() = default;

    void MarkSpecified(const OptionArgInstance& arg)
    {
        isSpecified.emplace(arg.info.GetID());
    }

    bool IsSpecified(Options::ID id) const
    {
        return isSpecified.find(id) != isSpecified.end();
    }

    void AddInput(const std::string& input)
    {
        inputs.emplace_back(input);
    }

    std::vector<std::string> GetInputs() const
    {
        return inputs;
    }

    void MarkWarned(Options::ID id)
    {
        warnedList.emplace(id);
    }

    bool IsWarned(Options::ID id) const
    {
        return warnedList.find(id) != warnedList.end();
    }

private:
    std::unordered_set<Options::ID> isSpecified;
    std::unordered_set<Options::ID> warnedList;
    std::vector<std::string> inputs;
};

std::unique_ptr<OptionTable> CreateOptionTable(bool frontendMode = false);
} // namespace Cangjie
#endif // CANGJIE_OPTION_OPTIONTABLE_H
