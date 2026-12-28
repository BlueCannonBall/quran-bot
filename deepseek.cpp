#include "deepseek.hpp"
#include "quran.hpp"
#include "search.hpp"
#include "Polyweb/polyweb.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <iostream>

namespace {
    // The model is allowed this many rounds of tool use before it must answer. A round may
    // carry any number of calls, so this bounds how often it can look at results and then
    // fetch something else: finding a verse, quoting it, and checking a hadith is already
    // three, and running out leaves it answering from memory.
    constexpr int max_tool_rounds = 5;

    const nlohmann::json search_tool = {
        {"type", "function"},
        {
            "function",
            {
                {"name", "web_search"},
                {"description", "Search the web for current information, or to verify a claim, find a source, or look up a fatwa, hadith, or news event. Prefer it whenever a question depends on recent or checkable facts."},
                {
                    "parameters",
                    {
                        {"type", "object"},
                        {
                            "properties",
                            {
                                {"query", {{"type", "string"}, {"description", "The search query"}}},
                            },
                        },
                        {"required", {"query"}},
                    },
                },
            },
        },
    };

    // Reading from the loaded corpus costs nothing, so the model is told to reach for
    // these rather than quote the Qur'an from memory
    const nlohmann::json quote_tool = {
        {"type", "function"},
        {
            "function",
            {
                {"name", "quote_quran"},
                {"description", "Retrieve the exact text of a verse or range of verses of the Qur'an. Use this for every Qur'anic quotation instead of quoting from memory, and to confirm that a verse says what you believe it says."},
                {
                    "parameters",
                    {
                        {"type", "object"},
                        {
                            "properties",
                            {
                                {"surah", {{"type", "integer"}, {"description", "Number of the surah, 1 to 114"}}},
                                {"first_ayah", {{"type", "integer"}, {"description", "First ayah of the range"}}},
                                {"last_ayah", {{"type", "integer"}, {"description", "Last ayah of the range, omitted for a single verse"}}},
                            },
                        },
                        {"required", {"surah", "first_ayah"}},
                    },
                },
            },
        },
    };

    const nlohmann::json quran_search_tool = {
        {"type", "function"},
        {
            "function",
            {
                {"name", "search_quran"},
                {"description", "Find verses of the Qur'an whose translation contains a given wording. Use it to locate a verse whose reference you do not remember, before quoting it with quote_quran."},
                {
                    "parameters",
                    {
                        {"type", "object"},
                        {
                            "properties",
                            {
                                {"pattern", {{"type", "string"}, {"description", "Words to look for in the English translation"}}},
                            },
                        },
                        {"required", {"pattern"}},
                    },
                },
            },
        },
    };

    // Whatever paragraph break the trailing newlines in text already amount to,
    // completed to a blank line; newlines are counted through trailing spaces too
    std::string paragraph_break(const std::string& text) {
        size_t newlines = 0;
        for (size_t i = text.size(); i > 0 && std::isspace((unsigned char) text[i - 1]); --i) {
            if (text[i - 1] == '\n') ++newlines;
        }
        if (newlines >= 2) return {};
        return newlines == 1 ? "\n" : "\n\n";
    }

    // A tool call can split the answer between two messages that carry no whitespace at
    // the join: one ends "...before writing." and the next starts "## The Method".
    // Joining them directly puts the heading on the previous line, where it is not a heading.
    std::string join_separator(const std::string& answer, const std::string& segment) {
        if (answer.empty() || segment.empty()) return {};

        size_t first = segment.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return {};
        char next = segment[first];

        bool block_start = next == '#' || next == '>' || segment.compare(first, 3, "```") == 0 ||
                           segment.compare(first, 3, "---") == 0 ||
                           ((next == '-' || next == '*' || next == '+') &&
                            first + 1 < segment.size() && std::isspace((unsigned char) segment[first + 1]));
        if (block_start) return paragraph_break(answer);

        // Otherwise the boundary is already spaced, or the model is carrying a sentence
        // across the tool call and a space is all that is missing
        if (first > 0 || std::isspace((unsigned char) answer.back())) return {};
        return " ";
    }

    // Appends one piece of the model-written answer to the displayed answer and returns
    // the piece itself in fragment, with nothing added at the join, for the stored
    // conversation. When tools were called since the previous piece, the displayed
    // answer gets a paragraph break and a line naming them either side of the join:
    // without it the reader sees the model stop mid-thought and resume elsewhere.
    // The model occasionally writes a tool call out as literal markup in its content
    // rather than returning it in tool_calls; that markup is stripped here and logged.
    // Returns whether anything was stripped.
    bool append_content(std::string& answer, const std::string& content, std::string& fragment,
                        const std::vector<std::string>& tools_called) {
        fragment.clear();
        // Only the bracketed token is markup. The bare word in prose is not, so an answer
        // that happens to discuss the format is left alone.
        size_t cut = std::string::npos;
        for (size_t marker = content.find("DSML"); marker != std::string::npos; marker = content.find("DSML", marker + 4)) {
            // The observed token is <||DSML||, whose bars are three bytes apiece, so the
            // bracket sits seven bytes back; the window allows for a closing slash too
            size_t start = content.rfind('<', marker);
            if (start != std::string::npos && marker - start <= 12) {
                cut = start;
                break;
            }
        }

        std::string segment = cut == std::string::npos ? content : content.substr(0, cut);
        if (cut != std::string::npos) {
            std::cerr << "[deepseek] tool call markup leaked into content, stripping it:\n"
                      << content << std::endl;
            while (!segment.empty() && std::isspace((unsigned char) segment.back())) {
                segment.pop_back();
            }
        }

        fragment = segment;
        if (segment.empty()) return cut != std::string::npos;

        if (!answer.empty() && !tools_called.empty()) {
            std::vector<std::string> unique_tools;
            for (const auto& tool : tools_called) {
                if (std::find(unique_tools.begin(), unique_tools.end(), tool) == unique_tools.end()) {
                    unique_tools.push_back(tool);
                }
            }
            answer += paragraph_break(answer);
            // Subtext only fades the colour inside an embed, so the bold label is what
            // sets the line apart from the prose it interrupts
            answer += "-# **Tools called:** ";
            for (size_t i = 0; i < unique_tools.size(); ++i) {
                if (i > 0) answer += ", ";
                answer += unique_tools[i];
            }
            answer += "\n\n";
        } else {
            answer += join_separator(answer, segment);
        }
        answer += segment;
        return cut != std::string::npos;
    }

    // The model writes these arguments, so a wrong type is its mistake to absorb, not
    // an exception to throw on a worker thread
    int int_argument(const nlohmann::json& arguments, const char* key) {
        if (auto it = arguments.find(key); it != arguments.end()) {
            if (it->is_number_integer()) return it->get<int>();
            if (it->is_string()) {
                try {
                    return std::stoi(it->get<std::string>());
                } catch (const std::exception&) {
                }
            }
        }
        return 0;
    }

    std::string string_argument(const nlohmann::json& arguments, const char* key) {
        if (auto it = arguments.find(key); it != arguments.end() && it->is_string()) {
            return it->get<std::string>();
        }
        return {};
    }

    struct Prices {
        double cache_hit;
        double cache_miss;
        double output;
    };

    // Per-token prices in USD (https://api-docs.deepseek.com/quick_start/pricing).
    // Peak is 01:00 to 04:00 and 06:00 to 10:00 UTC, Monday to Friday; everything else,
    // weekends included, is off peak and costs half.
    constexpr Prices flash_off_peak_prices = {0.003e-6, 0.15e-6, 0.60e-6};
    constexpr Prices flash_peak_prices = {0.006e-6, 0.30e-6, 1.20e-6};
    constexpr Prices pro_off_peak_prices = {0.022e-6, 0.66e-6, 1.98e-6};
    constexpr Prices pro_peak_prices = {0.044e-6, 1.32e-6, 3.96e-6};

    // weekday is 0 for Sunday, as tm_wday gives it
    constexpr bool is_peak(int weekday, int hour) {
        if (weekday == 0 || weekday == 6) return false;
        return (hour >= 1 && hour < 4) || (hour >= 6 && hour < 10);
    }

    bool peak_hour_now() {
        std::time_t now = std::time(nullptr);
        std::tm utc {};
#ifdef _WIN32
        gmtime_s(&utc, &now);
#else
        gmtime_r(&now, &utc);
#endif
        return is_peak(utc.tm_wday, utc.tm_hour);
    }

    const Prices& prices_now(bool fast) {
        bool peak = peak_hour_now();
        if (fast) return peak ? flash_peak_prices : flash_off_peak_prices;
        return peak ? pro_peak_prices : pro_off_peak_prices;
    }

    double usage_cost(const nlohmann::json& resp_json, const Prices& prices) {
        if (!resp_json.contains("usage")) return 0.0;
        const auto& usage = resp_json["usage"];
        int prompt_tokens = usage.value("prompt_tokens", 0);
        int cache_hit_tokens = usage.value("prompt_cache_hit_tokens", 0);
        int cache_miss_tokens = usage.value("prompt_cache_miss_tokens", prompt_tokens - cache_hit_tokens);
        return cache_hit_tokens * prices.cache_hit +
               cache_miss_tokens * prices.cache_miss +
               usage.value("completion_tokens", 0) * prices.output;
    }
} // namespace

std::expected<DeepSeekResponse, std::string> generate_content(nlohmann::json req, bool fast, const std::string& api_key, bool enable_search) {
    req["model"] = fast ? "deepseek-flash" : "deepseek-v4-pro";
    req["stream"] = false;

    size_t start_index = 0;
    if (req.contains("messages") && req["messages"].is_array() && !req["messages"].empty()) {
        start_index = req["messages"].size() - 1;
    }

    pw::ClientConfig config;
    config.tcp.recv_timeout = std::chrono::seconds(120);

    DeepSeekResponse result;
    result.cost = 0.0;

    // Built up across rounds, since an answer may be written in pieces either side of a
    // tool call rather than all at once in the final message
    std::string answer;
    // The same pieces joined without the tool-call lines, for the stored conversation:
    // those lines are this harness talking to the reader, not the model talking to itself
    std::string history_answer;
    std::vector<std::string> tools_since_fragment;
    bool answer_forced = false;
    for (int round = 0;; ++round) {
        // Searching is offered until the last round, which must produce an answer. The tool
        // stays declared either way, since taking it back mid conversation leaves the model
        // imitating its own tool call syntax in prose.
        bool tools_offered = enable_search && !answer_forced && round < max_tool_rounds;
        if (enable_search) {
            req["tools"] = nlohmann::json::array({quote_tool, quran_search_tool, search_tool});
            req["tool_choice"] = tools_offered ? "auto" : "none";
        }

        // Forbidding the tool does not stop the model wanting it: told only "none", it writes
        // the call it wanted out as prose instead. Saying so plainly is what stops it, and the
        // instruction is left out of the stored conversation so it colours only this request.
        nlohmann::json body = req;
        if (enable_search && !tools_offered) {
            body["messages"].push_back({
                {"role", "user"},
                {"content", "No further tool calls are available to you. Answer now, in prose, using only what you have already gathered."},
            });
        }

        pw::Response resp;
        if (auto status = pw::fetch("POST",
                "https://api.deepseek.com/chat/completions",
                resp,
                body.dump(),
                pw::Headers {
                    {"Content-Type", "application/json"},
                    {"Authorization", "Bearer " + api_key},
                },
                config);
            !status) {
            return std::unexpected("Request to `api.deepseek.com` failed!");
        } else if (resp.status_code_category() != 200) {
            return std::unexpected("Request to `api.deepseek.com` failed with status code " + std::to_string(resp.status_code) + ":\n```\n" + resp.body_string() + "\n```");
        }

        nlohmann::json resp_json;
        try {
            resp_json = nlohmann::json::parse(resp.body_string());
        } catch (const nlohmann::json::exception&) {
            return std::unexpected("DeepSeek returned a malformed response!");
        }
        if (!resp_json.contains("choices") || resp_json["choices"].empty()) {
            return std::unexpected("DeepSeek returned no choices:\n```\n" + resp.body_string() + "\n```");
        }

        result.cost += usage_cost(resp_json, prices_now(fast));
        result.model_version = resp_json.value("model", req["model"].get<std::string>());

        const auto& message = resp_json["choices"][0]["message"];
        // Servicing tool calls the last round didn't offer would loop forever
        if (tools_offered && message.contains("tool_calls") && message["tool_calls"].is_array() && !message["tool_calls"].empty()) {
            // DeepSeek requires reasoning_content to be passed back in assistant messages when tools are used.
            nlohmann::json assistant_message = {
                {"role", "assistant"},
                {"tool_calls", message["tool_calls"]},
            };
            if (message.contains("reasoning_content") && message["reasoning_content"].is_string()) {
                assistant_message["reasoning_content"] = message["reasoning_content"];
            }
            if (message.contains("content") && message["content"].is_string() && !message["content"].get<std::string>().empty()) {
                // The model often begins answering before it calls a tool, and carries on
                // where it left off afterwards, so this half of the answer must be kept
                std::string fragment;
                append_content(answer, message["content"].get<std::string>(), fragment, tools_since_fragment);
                if (!fragment.empty()) {
                    history_answer += join_separator(history_answer, fragment);
                    history_answer += fragment;
                    tools_since_fragment.clear();
                    assistant_message["content"] = fragment;
                }
            }
            req["messages"].push_back(std::move(assistant_message));
            for (const auto& tool_call : message["tool_calls"]) {
                std::string name;
                nlohmann::json arguments = nlohmann::json::object();
                if (tool_call.contains("function")) {
                    name = tool_call["function"].value("name", "");
                    try {
                        arguments = nlohmann::json::parse(tool_call["function"].value("arguments", "{}"));
                        if (!arguments.is_object()) arguments = nlohmann::json::object();
                    } catch (const nlohmann::json::exception&) {
                        // Leave the arguments empty, which each tool reports in its own way
                    }
                }
                tools_since_fragment.push_back(name.empty() ? "unknown" : name);

                std::string content;
                if (name == "quote_quran") {
                    content = quote_quran(int_argument(arguments, "surah"),
                        int_argument(arguments, "first_ayah"),
                        int_argument(arguments, "last_ayah"));
                } else if (name == "search_quran") {
                    content = search_quran_text(string_argument(arguments, "pattern"));
                } else if (name == "web_search") {
                    auto search_results = web_search(string_argument(arguments, "query"));
                    for (const auto& search_result : search_results.results) {
                        if (std::none_of(result.sources.begin(), result.sources.end(), [&search_result](const Source& source) {
                                return source.url == search_result.url;
                            })) {
                            result.sources.push_back({search_result.title, search_result.url});
                        }
                    }
                    content = format_search_results(search_results);
                } else {
                    // Any other name is a tool this bot does not offer. Say so, so the
                    // model can correct itself next round instead of being handed web
                    // results for a query it never wrote.
                    content = "Unknown tool '" + name + "'. The available tools are quote_quran, "
                              "search_quran, and web_search. Call one of those, or answer without tools.";
                }

                req["messages"].push_back({
                    {"role", "tool"},
                    {"tool_call_id", tool_call.value("id", "")},
                    {"content", content},
                });
            }
            continue;
        }

        bool leaked = false;
        std::string fragment;
        if (message.contains("content") && message["content"].is_string()) {
            leaked = append_content(answer, message["content"].get<std::string>(), fragment, tools_since_fragment);
        }
        if (!fragment.empty()) {
            history_answer += join_separator(history_answer, fragment);
            history_answer += fragment;
            tools_since_fragment.clear();
        }

        // One more round, with the tool forbidden rather than absent, to finish in prose
        if ((leaked || answer.empty()) && !answer_forced) {
            answer_forced = true;
            continue;
        }
        if (answer.empty()) {
            return std::unexpected("DeepSeek returned an empty response!");
        }

        // Logged so that an answer which arrives in Discord looking wrong can be compared
        // against what the model actually returned, which is otherwise unrecoverable
        std::cerr << "[deepseek] answer after " << (round + 1) << " round(s), "
                  << answer.size() << " bytes:\n"
                  << answer << "\n[deepseek] end of answer" << std::endl;

        bool had_prior_content = false;
        for (size_t i = start_index + 1; i < req["messages"].size(); ++i) {
            const auto& m = req["messages"][i];
            if (m.value("role", "") == "assistant" && m.contains("content") && m["content"].is_string() && !m["content"].get<std::string>().empty()) {
                had_prior_content = true;
                break;
            }
        }

        nlohmann::json final_assistant = {
            {"role", "assistant"},
            {"content", (had_prior_content && !fragment.empty()) ? fragment : history_answer},
        };
        if (message.contains("reasoning_content") && message["reasoning_content"].is_string()) {
            final_assistant["reasoning_content"] = message["reasoning_content"];
        }
        req["messages"].push_back(std::move(final_assistant));

        result.new_messages = nlohmann::json::array();
        for (size_t i = start_index; i < req["messages"].size(); ++i) {
            result.new_messages.push_back(req["messages"][i]);
        }

        result.text = std::move(answer);
        return result;
    }
}
