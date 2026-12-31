/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file TreeSitterQuery.cpp TreeSitterQuery implementation */
/*
    Qore Programming Language

    Copyright (C) 2026 Qore Technologies, s.r.o.

    This library is free software; you can redistribute it and/or
    modify it under the terms of the GNU Lesser General Public
    License as published by the Free Software Foundation; either
    version 2.1 of the License, or (at your option) any later version.

    This library is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
    Lesser General Public License for more details.

    You should have received a copy of the GNU Lesser General Public
    License along with this library; if not, write to the Free Software
    Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#include "TreeSitterQuery.h"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <cassert>
#include <cstdio>

namespace {
// Compile flags for #match? and #not-match? predicates:
// - PCRE2_UTF: match UTF-8 code points (matching tree-sitter node text and Qore's own regexes)
// - PCRE2_MATCH_INVALID_UTF: tolerate invalid UTF-8 bytes in subjects (never matching across them) so one bad byte in
//   a comment or literal does not abort queries for an entire file
// - PCRE2_NEVER_BACKSLASH_C: forbid \C single-byte escapes that can split UTF-8 sequences
// - PCRE2_DOLLAR_ENDONLY: '$' matches only at the very end of the subject, not before a trailing '\n'
// - PCRE2_ALLOW_EMPTY_CLASS: preserve ECMAScript '[]' (never matches) and '[^]' (any character incl. '\n')
// - PCRE2_MATCH_UNSET_BACKREF: preserve ECMAScript backreference to an unmatched group matching empty string
// - PCRE2_AUTO_CALLOUT: invoke pcre2_cancel_callout periodically during matching for timeout/cancellation checks
constexpr uint32_t RegexCompileOptions = PCRE2_UTF | PCRE2_MATCH_INVALID_UTF | PCRE2_NEVER_BACKSLASH_C
    | PCRE2_DOLLAR_ENDONLY | PCRE2_ALLOW_EMPTY_CLASS | PCRE2_MATCH_UNSET_BACKREF | PCRE2_AUTO_CALLOUT;

struct TSQueryDeleter {
    void operator()(TSQuery* q) const {
        if (q) {
            ts_query_delete(q);
        }
    }
};
typedef std::unique_ptr<TSQuery, TSQueryDeleter> TSQueryPtr;

// Formats a pattern snippet for error messages: truncates at a UTF-8 character boundary (at most max_chars code points),
// escapes ASCII control characters and embedded NUL bytes, and hex-escapes any invalid UTF-8 bytes so the exception
// description is always valid, single-line UTF-8.
std::string format_pattern_snippet(const char* pat, size_t pat_len, size_t max_chars = 128) {
    std::string out;
    out.reserve(pat_len < max_chars ? pat_len : max_chars + 16);
    size_t i = 0;
    size_t chars = 0;
    auto append_hex = [&out](unsigned char c) {
        char buf[5];
        std::snprintf(buf, sizeof(buf), "\\x%02x", static_cast<unsigned>(c));
        out.append(buf, 4);
    };
    while (i < pat_len && chars < max_chars) {
        unsigned char c = static_cast<unsigned char>(pat[i]);
        if (c < 0x80) {
            if (c == '\n') {
                out.append("\\n");
            } else if (c == '\r') {
                out.append("\\r");
            } else if (c == '\t') {
                out.append("\\t");
            } else if (c < 0x20 || c == 0x7f) {
                append_hex(c);
            } else {
                out.push_back(static_cast<char>(c));
            }
            ++i;
            ++chars;
            continue;
        }
        size_t seq_len = 0;
        if ((c & 0xe0) == 0xc0 && c >= 0xc2) {
            seq_len = 2;
        } else if ((c & 0xf0) == 0xe0) {
            seq_len = 3;
        } else if ((c & 0xf8) == 0xf0 && c <= 0xf4) {
            seq_len = 4;
        }
        bool valid = seq_len > 0 && i + seq_len <= pat_len;
        if (valid) {
            unsigned char c1 = static_cast<unsigned char>(pat[i + 1]);
            if ((c1 & 0xc0) != 0x80) {
                valid = false;
            } else if (seq_len == 3) {
                unsigned char c2 = static_cast<unsigned char>(pat[i + 2]);
                if ((c2 & 0xc0) != 0x80
                    || (c == 0xe0 && c1 < 0xa0)
                    || (c == 0xed && c1 >= 0xa0)) {
                    valid = false;
                }
            } else if (seq_len == 4) {
                unsigned char c2 = static_cast<unsigned char>(pat[i + 2]);
                unsigned char c3 = static_cast<unsigned char>(pat[i + 3]);
                if ((c2 & 0xc0) != 0x80 || (c3 & 0xc0) != 0x80
                    || (c == 0xf0 && c1 < 0x90)
                    || (c == 0xf4 && c1 >= 0x90)) {
                    valid = false;
                }
            }
        }
        if (valid) {
            out.append(pat + i, seq_len);
            i += seq_len;
        } else {
            append_hex(c);
            ++i;
        }
        ++chars;
    }
    if (i < pat_len) {
        out.append("...");
    }
    return out;
}

struct Pcre2CodeDeleter {
    void operator()(pcre2_code* p) const {
        if (p) {
            pcre2_code_free(p);
        }
    }
};
typedef std::unique_ptr<pcre2_code, Pcre2CodeDeleter> Pcre2CodePtr;

struct Pcre2CompileContextDeleter {
    void operator()(pcre2_compile_context* p) const {
        if (p) {
            pcre2_compile_context_free(p);
        }
    }
};
typedef std::unique_ptr<pcre2_compile_context, Pcre2CompileContextDeleter> Pcre2CompileContextPtr;

struct Pcre2MatchContextDeleter {
    void operator()(pcre2_match_context* p) const {
        if (p) {
            pcre2_match_context_free(p);
        }
    }
};
typedef std::unique_ptr<pcre2_match_context, Pcre2MatchContextDeleter> Pcre2MatchContextPtr;

struct Pcre2MatchDataDeleter {
    void operator()(pcre2_match_data* p) const {
        if (p) {
            pcre2_match_data_free(p);
        }
    }
};
typedef std::unique_ptr<pcre2_match_data, Pcre2MatchDataDeleter> Pcre2MatchDataPtr;

struct RegexCalloutState {
    ExceptionSink* xsink;
    unsigned count;
};

int pcre2_cancel_callout(pcre2_callout_block* /*block*/, void* data) {
    auto* state = static_cast<RegexCalloutState*>(data);
    if (!(state->count++ % TreeSitterQuery::RegexCancelCheckInterval)
        && qore_check_cancel(state->xsink, "matching a tree-sitter query pattern")) {
        return PCRE2_ERROR_CALLOUT;
    }
    return 0;
}

std::string pcre2_error_message(int errcode) {
    PCRE2_UCHAR buf[256];
    int rc = pcre2_get_error_message(errcode, buf, sizeof(buf));
    if (rc < 0) {
        return "unknown PCRE2 error";
    }
    return std::string(reinterpret_cast<const char*>(buf));
}

// deletes a query cursor when it goes out of scope
struct CursorDeleter {
    void operator()(TSQueryCursor* cursor) const {
        ts_query_cursor_delete(cursor);
    }
};
typedef std::unique_ptr<TSQueryCursor, CursorDeleter> CursorHolder;

// returns true with an exception raised for a cancellation; for each step of a loop, checks in each 100th
bool check_loop(unsigned& count, ExceptionSink* xsink) {
    return !(count++ % 100) && qore_check_cancel(xsink, "iterating tree-sitter query results");
}
}

struct TreeSitterQuery::CompiledRegex {
    Pcre2CodePtr code;
    explicit CompiledRegex(Pcre2CodePtr c) : code(std::move(c)) {
    }
};

TreeSitterQuery::TreeSitterQuery(const char* lang_name, const char* query_source, size_t query_len,
                                 ExceptionSink* xsink)
    : query(nullptr), language(nullptr), source(query_source, query_len) {

    language = TreeSitterLanguages::getLanguage(lang_name);
    if (!language) {
        raiseTreeSitterException(xsink, "TREESITTER-LANGUAGE-ERROR",
            "Unknown language: '%s'", lang_name);
        return;
    }

    uint32_t error_offset;
    TSQueryError error_type;

    TSQueryPtr qguard(ts_query_new(language, query_source, query_len, &error_offset, &error_type));

    if (!qguard) {
        const char* error_msg;
        switch (error_type) {
            case TSQueryErrorSyntax:
                error_msg = "syntax error";
                break;
            case TSQueryErrorNodeType:
                error_msg = "invalid node type";
                break;
            case TSQueryErrorField:
                error_msg = "invalid field name";
                break;
            case TSQueryErrorCapture:
                error_msg = "invalid capture name";
                break;
            case TSQueryErrorStructure:
                error_msg = "invalid query structure";
                break;
            case TSQueryErrorLanguage:
                error_msg = "language version mismatch";
                break;
            default:
                error_msg = "unknown error";
                break;
        }
        raiseTreeSitterException(xsink, "TREESITTER-QUERY-ERROR",
            "Query error at offset %u: %s", error_offset, error_msg);
        return;
    }

    query = qguard.get();
    if (!compilePredicateRegexes(xsink)) {
        query = nullptr;
        return;
    }
    qguard.release();
}

TreeSitterQuery::~TreeSitterQuery() {
    if (query) {
        ts_query_delete(query);
    }
}

std::string TreeSitterQuery::getNodeText(TSNode node, const std::string& src) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    if (start >= src.size() || end > src.size()) {
        return "";
    }
    return src.substr(start, end - start);
}

bool TreeSitterQuery::compilePredicateRegexes(ExceptionSink* xsink) {
    assert(query);
    uint32_t pattern_count = ts_query_pattern_count(query);
    Pcre2CompileContextPtr cc;

    for (uint32_t p = 0; p < pattern_count; ++p) {
        uint32_t step_count = 0;
        const TSQueryPredicateStep* steps = ts_query_predicates_for_pattern(query, p, &step_count);
        uint32_t i = 0;
        while (i < step_count) {
            if (steps[i].type != TSQueryPredicateStepTypeString) {
                while (i < step_count && steps[i].type != TSQueryPredicateStepTypeDone) {
                    ++i;
                }
                if (i < step_count) {
                    ++i;
                }
                continue;
            }
            uint32_t name_len = 0;
            const char* pred_name = ts_query_string_value_for_id(query, steps[i].value_id, &name_len);
            std::string predicate(pred_name, name_len);
            ++i;

            struct PredicateArg {
                enum { CAPTURE, STRING } type;
                uint32_t value_id;
            };
            std::vector<PredicateArg> args;
            while (i < step_count && steps[i].type != TSQueryPredicateStepTypeDone) {
                PredicateArg arg;
                arg.type = (steps[i].type == TSQueryPredicateStepTypeCapture)
                    ? PredicateArg::CAPTURE : PredicateArg::STRING;
                arg.value_id = steps[i].value_id;
                args.push_back(arg);
                ++i;
            }
            if (i < step_count) {
                ++i;  // skip Done
            }

            if ((predicate != "match?" && predicate != "not-match?")
                || args.size() < 2
                || args[0].type != PredicateArg::CAPTURE
                || args[1].type != PredicateArg::STRING) {
                continue;
            }

            uint32_t str_id = args[1].value_id;
            if (regex_cache.find(str_id) != regex_cache.end()) {
                continue;
            }

            if (qore_check_cancel(xsink, "compiling a tree-sitter query pattern")) {
                return false;
            }

            if (!cc) {
                cc.reset(pcre2_compile_context_create(nullptr));
                if (!cc) {
                    raiseTreeSitterException(xsink, "TREESITTER-QUERY-ERROR",
                        "Failed to allocate PCRE2 compile context for #%s predicate", predicate.c_str());
                    return false;
                }
                pcre2_set_parens_nest_limit(cc.get(), RegexParensNestLimit);
                pcre2_set_max_pattern_length(cc.get(), RegexMaxPatternLength);
            }

            uint32_t pat_len = 0;
            const char* pat = ts_query_string_value_for_id(query, str_id, &pat_len);
            int errcode = 0;
            PCRE2_SIZE erroffset = 0;
            Pcre2CodePtr code(pcre2_compile(reinterpret_cast<PCRE2_SPTR8>(pat), pat_len, RegexCompileOptions,
                &errcode, &erroffset, cc.get()));
            if (!code) {
                std::string snippet = format_pattern_snippet(pat, pat_len);
                std::string msg = pcre2_error_message(errcode);
                raiseTreeSitterException(xsink, "TREESITTER-QUERY-ERROR",
                    "Invalid regular expression in #%s predicate at offset %zu ('%s'): %s",
                    predicate.c_str(), static_cast<size_t>(erroffset), snippet.c_str(), msg.c_str());
                return false;
            }

            regex_cache.emplace(str_id, std::make_shared<const CompiledRegex>(std::move(code)));
        }
    }
    return true;
}

bool TreeSitterQuery::matches(uint32_t string_id, const std::string& text, ExceptionSink* xsink) const {
    auto it = regex_cache.find(string_id);
    if (it == regex_cache.end() || !it->second || !it->second->code) {
        return false;
    }
    const pcre2_code* code = it->second->code.get();

    Pcre2MatchContextPtr mc(pcre2_match_context_create(nullptr));
    Pcre2MatchDataPtr md(pcre2_match_data_create_from_pattern(code, nullptr));
    if (!mc || !md) {
        raiseTreeSitterException(xsink, "TREESITTER-QUERY-ERROR",
            "Failed to allocate PCRE2 match state for query predicate");
        return false;
    }

    pcre2_set_match_limit(mc.get(), RegexMatchLimit);
    pcre2_set_depth_limit(mc.get(), RegexDepthLimit);
    pcre2_set_heap_limit(mc.get(), RegexHeapLimit);
    RegexCalloutState state{xsink, 0};
    pcre2_set_callout(mc.get(), pcre2_cancel_callout, &state);

    // Run in PCRE2's interpreter (PCRE2_NO_JIT) so match_limit, depth_limit, heap_limit, and auto-callout
    // cancellation checks behave identically across Linux, macOS, and Valgrind without C stack recursion.
    int rc = pcre2_match(code, reinterpret_cast<PCRE2_SPTR8>(text.data()), text.size(), 0,
        PCRE2_NO_JIT, md.get(), mc.get());
    if (rc >= 0) {
        return true;
    }
    if (rc == PCRE2_ERROR_NOMATCH) {
        return false;
    }
    if (rc == PCRE2_ERROR_CALLOUT) {
        assert(*xsink);
        return false;
    }
    std::string msg = pcre2_error_message(rc);
    switch (rc) {
        case PCRE2_ERROR_MATCHLIMIT:
            raiseTreeSitterException(xsink, "TREESITTER-QUERY-ERROR",
                "the search for a predicate's pattern exceeded the match limit (at most %u): %s",
                RegexMatchLimit, msg.c_str());
            break;
        case PCRE2_ERROR_DEPTHLIMIT:
            raiseTreeSitterException(xsink, "TREESITTER-QUERY-ERROR",
                "the search for a predicate's pattern exceeded the backtracking depth limit (at most %u): %s",
                RegexDepthLimit, msg.c_str());
            break;
        case PCRE2_ERROR_HEAPLIMIT:
            raiseTreeSitterException(xsink, "TREESITTER-QUERY-ERROR",
                "the search for a predicate's pattern exceeded the heap limit (at most %u KiB): %s",
                RegexHeapLimit, msg.c_str());
            break;
        default:
            raiseTreeSitterException(xsink, "TREESITTER-QUERY-ERROR",
                "the search for a predicate's pattern failed (PCRE2 error %d): %s",
                rc, msg.c_str());
            break;
    }
    return false;
}

void TreeSitterQuery::applyCursorSettings(TSQueryCursor* cursor) const {
    if (has_byte_range) {
        ts_query_cursor_set_byte_range(cursor, byte_range_start, byte_range_end);
    }
    if (has_point_range) {
        ts_query_cursor_set_point_range(cursor, point_range_start, point_range_end);
    }
    if (has_max_start_depth) {
        ts_query_cursor_set_max_start_depth(cursor, max_start_depth);
    }
}

bool TreeSitterQuery::evaluatePredicates(uint32_t pattern_index, const TSQueryMatch& match,
                                          const std::string& src, ExceptionSink* xsink,
                                          const QoreHashNode* metadata) const {
    if (!query) {
        return true;
    }

    uint32_t step_count;
    const TSQueryPredicateStep* steps = ts_query_predicates_for_pattern(query, pattern_index, &step_count);
    if (step_count == 0) {
        return true;
    }

    // Parse predicate steps into individual predicates (delimited by Done steps)
    uint32_t i = 0;
    while (i < step_count) {
        // First step should be the predicate name (a String type)
        if (steps[i].type != TSQueryPredicateStepTypeString) {
            // Skip to next Done
            while (i < step_count && steps[i].type != TSQueryPredicateStepTypeDone) {
                ++i;
            }
            if (i < step_count) {
                ++i;
            }
            continue;
        }

        uint32_t name_len;
        const char* pred_name = ts_query_string_value_for_id(query, steps[i].value_id, &name_len);
        std::string predicate(pred_name, name_len);
        ++i;

        // Collect arguments until Done
        struct PredicateArg {
            enum { CAPTURE, STRING } type;
            uint32_t value_id;  // capture index or string id
        };
        std::vector<PredicateArg> args;
        while (i < step_count && steps[i].type != TSQueryPredicateStepTypeDone) {
            PredicateArg arg;
            if (steps[i].type == TSQueryPredicateStepTypeCapture) {
                arg.type = PredicateArg::CAPTURE;
                arg.value_id = steps[i].value_id;
            } else {
                arg.type = PredicateArg::STRING;
                arg.value_id = steps[i].value_id;
            }
            args.push_back(arg);
            ++i;
        }
        if (i < step_count) {
            ++i;  // skip Done
        }

        // Helper to get text for a capture argument from the match
        auto getCaptureText = [&](uint32_t capture_index) -> std::string {
            for (uint16_t c = 0; c < match.capture_count; c++) {
                if (match.captures[c].index == capture_index) {
                    return getNodeText(match.captures[c].node, src);
                }
            }
            return "";
        };

        auto getStringValue = [&](uint32_t string_id) -> std::string {
            uint32_t len;
            const char* val = ts_query_string_value_for_id(query, string_id, &len);
            return std::string(val, len);
        };

        // Evaluate the predicate
        if (predicate == "eq?" || predicate == "not-eq?") {
            if (args.size() < 2) {
                continue;
            }
            std::string lhs;
            if (args[0].type == PredicateArg::CAPTURE) {
                lhs = getCaptureText(args[0].value_id);
            } else {
                lhs = getStringValue(args[0].value_id);
            }
            std::string rhs;
            if (args[1].type == PredicateArg::CAPTURE) {
                rhs = getCaptureText(args[1].value_id);
            } else {
                rhs = getStringValue(args[1].value_id);
            }
            bool eq = (lhs == rhs);
            if (predicate == "eq?" && !eq) {
                return false;
            }
            if (predicate == "not-eq?" && eq) {
                return false;
            }
        } else if (predicate == "match?" || predicate == "not-match?") {
            if (args.size() < 2 || args[0].type != PredicateArg::CAPTURE
                || args[1].type != PredicateArg::STRING) {
                continue;
            }
            std::string text = getCaptureText(args[0].value_id);
            bool matched = matches(args[1].value_id, text, xsink);
            if (*xsink) {
                return false;
            }
            if (predicate == "match?" && !matched) {
                return false;
            }
            if (predicate == "not-match?" && matched) {
                return false;
            }
        } else if (predicate == "any-of?" || predicate == "not-any-of?") {
            if (args.size() < 2 || args[0].type != PredicateArg::CAPTURE) {
                continue;
            }
            std::string text = getCaptureText(args[0].value_id);
            bool found = false;
            for (size_t a = 1; a < args.size(); a++) {
                std::string val;
                if (args[a].type == PredicateArg::STRING) {
                    val = getStringValue(args[a].value_id);
                } else {
                    val = getCaptureText(args[a].value_id);
                }
                if (text == val) {
                    found = true;
                    break;
                }
            }
            if (predicate == "any-of?" && !found) {
                return false;
            }
            if (predicate == "not-any-of?" && found) {
                return false;
            }
        } else if (predicate == "is?" || predicate == "is-not?") {
            // #is? and #is-not? check metadata set by a prior query (e.g., locals.scm)
            if (args.size() < 1) {
                continue;
            }
            // First arg is the property name (usually a string like "local")
            std::string prop_name;
            uint32_t capture_idx = UINT32_MAX;
            if (args[0].type == PredicateArg::CAPTURE) {
                capture_idx = args[0].value_id;
                // Property name comes from arg[1] if present, otherwise use "local" default
                if (args.size() >= 2 && args[1].type == PredicateArg::STRING) {
                    prop_name = getStringValue(args[1].value_id);
                } else {
                    continue;
                }
            } else {
                prop_name = getStringValue(args[0].value_id);
                // Capture is arg[1] if present
                if (args.size() >= 2 && args[1].type == PredicateArg::CAPTURE) {
                    capture_idx = args[1].value_id;
                }
            }

            // Check if the captured node is in the metadata
            bool found_in_metadata = false;
            if (metadata && capture_idx != UINT32_MAX) {
                // Find the capture node
                TSNode cap_node = {};
                bool have_node = false;
                for (uint16_t c = 0; c < match.capture_count; c++) {
                    if (match.captures[c].index == capture_idx) {
                        cap_node = match.captures[c].node;
                        have_node = true;
                        break;
                    }
                }
                if (have_node) {
                    uint32_t node_start = ts_node_start_byte(cap_node);
                    uint32_t node_end = ts_node_end_byte(cap_node);
                    // Look up prop_name in metadata; value is a list of {start_byte, end_byte} hashes
                    QoreValue prop_val = metadata->getKeyValue(prop_name.c_str());
                    if (prop_val.getType() == NT_LIST) {
                        const QoreListNode* ranges = prop_val.get<const QoreListNode>();
                        ConstListIterator li(ranges);
                        while (li.next()) {
                            if (li.getValue().getType() == NT_HASH) {
                                const QoreHashNode* rh = li.getValue().get<const QoreHashNode>();
                                uint32_t rs = static_cast<uint32_t>(rh->getKeyValue("start_byte").getAsBigInt());
                                uint32_t re = static_cast<uint32_t>(rh->getKeyValue("end_byte").getAsBigInt());
                                if (rs == node_start && re == node_end) {
                                    found_in_metadata = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }

            if (predicate == "is?" && !found_in_metadata) {
                return false;
            }
            if (predicate == "is-not?" && found_in_metadata) {
                return false;
            }
        } else if (predicate == "set!") {
            // #set! is a directive, not a filter — skip it during predicate evaluation
            continue;
        }
        // Other unknown predicates are silently ignored
    }

    return true;
}

QoreHashNode* TreeSitterQuery::collectDirectives(uint32_t pattern_index, const TSQueryMatch& match,
                                                   const std::string& src, ExceptionSink* xsink) const {
    if (!query) {
        return nullptr;
    }

    uint32_t step_count;
    const TSQueryPredicateStep* steps = ts_query_predicates_for_pattern(query, pattern_index, &step_count);
    if (step_count == 0) {
        return nullptr;
    }

    QoreHashNode* directives = nullptr;
    uint32_t i = 0;
    while (i < step_count) {
        if (steps[i].type != TSQueryPredicateStepTypeString) {
            while (i < step_count && steps[i].type != TSQueryPredicateStepTypeDone) {
                ++i;
            }
            if (i < step_count) {
                ++i;
            }
            continue;
        }

        uint32_t name_len;
        const char* pred_name = ts_query_string_value_for_id(query, steps[i].value_id, &name_len);
        std::string predicate(pred_name, name_len);
        ++i;

        // Collect arguments
        std::vector<std::pair<int, uint32_t>> dargs;
        while (i < step_count && steps[i].type != TSQueryPredicateStepTypeDone) {
            dargs.push_back({steps[i].type == TSQueryPredicateStepTypeCapture ? 0 : 1, steps[i].value_id});
            ++i;
        }
        if (i < step_count) {
            ++i;
        }

        if (predicate == "set!") {
            if (dargs.size() >= 2 && dargs[0].first == 1 && dargs[1].first == 1) {
                uint32_t klen, vlen;
                const char* key = ts_query_string_value_for_id(query, dargs[0].second, &klen);
                const char* val = ts_query_string_value_for_id(query, dargs[1].second, &vlen);
                if (key && val) {
                    if (!directives) {
                        directives = new QoreHashNode(autoTypeInfo);
                    }
                    directives->setKeyValue(std::string(key, klen).c_str(),
                        new QoreStringNode(val, vlen, QCS_UTF8), xsink);
                }
            } else if (dargs.size() >= 1 && dargs[0].first == 1) {
                uint32_t klen;
                const char* key = ts_query_string_value_for_id(query, dargs[0].second, &klen);
                if (key) {
                    if (!directives) {
                        directives = new QoreHashNode(autoTypeInfo);
                    }
                    directives->setKeyValue(std::string(key, klen).c_str(), true, xsink);
                }
            }
        }
    }

    return directives;
}

QoreHashNode* TreeSitterQuery::resolveLocals(const char* lang_name, TreeSitterNode* node,
                                              ExceptionSink* xsink) {
    QoreStringNode* locals_src = TreeSitterLanguages::getQuery(lang_name, "locals", xsink);
    if (!locals_src || *xsink) {
        if (locals_src) {
            locals_src->deref();
        }
        return nullptr;
    }

    TreeSitterQuery locals_query(lang_name, locals_src->c_str(), locals_src->size(), xsink);
    locals_src->deref();
    if (*xsink || !locals_query.isValid()) {
        return nullptr;
    }

    const std::string& src = node->getSource();

    CursorHolder holder(ts_query_cursor_new());
    TSQueryCursor* cursor = holder.get();
    unsigned checked = 0;
    ts_query_cursor_exec(cursor, locals_query.getQuery(), node->getNode());

    struct ScopeInfo {
        uint32_t start_byte;
        uint32_t end_byte;
        std::vector<std::string> definitions;
    };
    std::vector<ScopeInfo> scopes;

    struct RefInfo {
        uint32_t start_byte;
        uint32_t end_byte;
        std::string name;
    };
    std::vector<RefInfo> references;

    TSQueryMatch match;
    while (ts_query_cursor_next_match(cursor, &match)) {
        if (check_loop(checked, xsink)) {
            return nullptr;
        }
        for (uint16_t i = 0; i < match.capture_count; i++) {
            uint32_t cname_len;
            const char* cap_name = ts_query_capture_name_for_id(locals_query.getQuery(),
                match.captures[i].index, &cname_len);
            std::string capture_name(cap_name, cname_len);
            TSNode cap_node = match.captures[i].node;

            if (capture_name == "local.scope") {
                ScopeInfo scope;
                scope.start_byte = ts_node_start_byte(cap_node);
                scope.end_byte = ts_node_end_byte(cap_node);
                scopes.push_back(scope);
            } else if (capture_name == "local.definition") {
                std::string def_name = getNodeText(cap_node, src);
                uint32_t def_start = ts_node_start_byte(cap_node);
                for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
                    if (def_start >= it->start_byte && def_start < it->end_byte) {
                        it->definitions.push_back(def_name);
                        break;
                    }
                }
            } else if (capture_name == "local.reference") {
                RefInfo ref;
                ref.start_byte = ts_node_start_byte(cap_node);
                ref.end_byte = ts_node_end_byte(cap_node);
                ref.name = getNodeText(cap_node, src);
                references.push_back(ref);
            }
        }
    }

    ReferenceHolder<QoreListNode> local_ranges(new QoreListNode(autoTypeInfo), xsink);
    for (const auto& ref : references) {
        bool is_local = false;
        for (const auto& scope : scopes) {
            if (check_loop(checked, xsink)) {
                return nullptr;
            }
            if (ref.start_byte >= scope.start_byte && ref.end_byte <= scope.end_byte) {
                for (const auto& def : scope.definitions) {
                    if (check_loop(checked, xsink)) {
                        return nullptr;
                    }
                    if (def == ref.name) {
                        is_local = true;
                        break;
                    }
                }
                if (is_local) {
                    break;
                }
            }
        }
        if (is_local) {
            QoreHashNode* range = new QoreHashNode(autoTypeInfo);
            range->setKeyValue("start_byte", static_cast<int64>(ref.start_byte), xsink);
            range->setKeyValue("end_byte", static_cast<int64>(ref.end_byte), xsink);
            local_ranges->push(range, xsink);
        }
    }

    QoreHashNode* metadata = new QoreHashNode(autoTypeInfo);
    metadata->setKeyValue("local", local_ranges.release(), xsink);
    return metadata;
}

QoreListNode* TreeSitterQuery::execute(TreeSitterNode* node, ExceptionSink* xsink,
                                        const QoreHashNode* metadata) {
    if (!query || !node) {
        return new QoreListNode(autoTypeInfo);
    }

    const std::string& src = node->getSource();

    CursorHolder holder(ts_query_cursor_new());
    TSQueryCursor* cursor = holder.get();
    unsigned checked = 0;
    ts_query_cursor_exec(cursor, query, node->getNode());
    applyCursorSettings(cursor);

    ReferenceHolder<QoreListNode> matches(new QoreListNode(autoTypeInfo), xsink);
    TSQueryMatch match;

    while (ts_query_cursor_next_match(cursor, &match)) {
        if (check_loop(checked, xsink)) {
            return nullptr;
        }
        if (!evaluatePredicates(match.pattern_index, match, src, xsink, metadata)) {
            if (*xsink) {
                return nullptr;
            }
            continue;
        }

        QoreHashNode* match_hash = new QoreHashNode(autoTypeInfo);
        match_hash->setKeyValue("pattern_index", static_cast<int64>(match.pattern_index), xsink);

        QoreListNode* captures = new QoreListNode(autoTypeInfo);
        for (uint16_t i = 0; i < match.capture_count; i++) {
            const TSQueryCapture& capture = match.captures[i];

            QoreHashNode* capture_hash = new QoreHashNode(autoTypeInfo);
            uint32_t name_len;
            const char* name = ts_query_capture_name_for_id(query, capture.index, &name_len);
            capture_hash->setKeyValue("name", new QoreStringNode(name, name_len, QCS_UTF8), xsink);
            capture_hash->setKeyValue("node", TreeSitterNode::buildNodeInfo(capture.node, src, xsink), xsink);

            QoreHashNode* directives = collectDirectives(match.pattern_index, match, src, xsink);
            if (directives) {
                capture_hash->setKeyValue("directives", directives, xsink);
            }

            captures->push(capture_hash, xsink);
        }
        match_hash->setKeyValue("captures", captures, xsink);
        matches->push(match_hash, xsink);
    }

    return matches.release();
}

QoreListNode* TreeSitterQuery::captures(TreeSitterNode* node, ExceptionSink* xsink,
                                         const QoreHashNode* metadata) {
    if (!query || !node) {
        return new QoreListNode(autoTypeInfo);
    }

    const std::string& src = node->getSource();

    CursorHolder holder(ts_query_cursor_new());
    TSQueryCursor* cursor = holder.get();
    unsigned checked = 0;
    ts_query_cursor_exec(cursor, query, node->getNode());
    applyCursorSettings(cursor);

    ReferenceHolder<QoreListNode> all_captures(new QoreListNode(autoTypeInfo), xsink);
    TSQueryMatch match;
    uint32_t capture_index;

    while (ts_query_cursor_next_capture(cursor, &match, &capture_index)) {
        if (check_loop(checked, xsink)) {
            return nullptr;
        }
        if (!evaluatePredicates(match.pattern_index, match, src, xsink, metadata)) {
            if (*xsink) {
                return nullptr;
            }
            ts_query_cursor_remove_match(cursor, match.id);
            continue;
        }

        const TSQueryCapture& capture = match.captures[capture_index];

        QoreHashNode* capture_hash = new QoreHashNode(autoTypeInfo);
        uint32_t name_len;
        const char* name = ts_query_capture_name_for_id(query, capture.index, &name_len);
        capture_hash->setKeyValue("name", new QoreStringNode(name, name_len, QCS_UTF8), xsink);
        capture_hash->setKeyValue("pattern_index", static_cast<int64>(match.pattern_index), xsink);
        capture_hash->setKeyValue("node", TreeSitterNode::buildNodeInfo(capture.node, src, xsink), xsink);

        QoreHashNode* directives = collectDirectives(match.pattern_index, match, src, xsink);
        if (directives) {
            capture_hash->setKeyValue("directives", directives, xsink);
        }

        all_captures->push(capture_hash, xsink);
    }

    return all_captures.release();
}

uint32_t TreeSitterQuery::getPatternCount() const {
    return query ? ts_query_pattern_count(query) : 0;
}

uint32_t TreeSitterQuery::getCaptureCount() const {
    return query ? ts_query_capture_count(query) : 0;
}

uint32_t TreeSitterQuery::getStringCount() const {
    return query ? ts_query_string_count(query) : 0;
}

const char* TreeSitterQuery::getCaptureName(uint32_t index) const {
    if (!query) {
        return nullptr;
    }
    uint32_t len;
    return ts_query_capture_name_for_id(query, index, &len);
}

uint32_t TreeSitterQuery::getPatternStartByte(uint32_t pattern_index) const {
    return query ? ts_query_start_byte_for_pattern(query, pattern_index) : 0;
}

bool TreeSitterQuery::isPatternGuaranteedAtStep(uint32_t pattern_index) const {
    return query ? ts_query_is_pattern_guaranteed_at_step(query, pattern_index) : false;
}

void TreeSitterQuery::disableCapture(const char* name) {
    if (query) {
        ts_query_disable_capture(query, name, strlen(name));
    }
}

void TreeSitterQuery::disablePattern(uint32_t pattern_index) {
    if (query) {
        ts_query_disable_pattern(query, pattern_index);
    }
}

void TreeSitterQuery::setByteRange(uint32_t start, uint32_t end) {
    has_byte_range = true;
    byte_range_start = start;
    byte_range_end = end;
}

void TreeSitterQuery::setPointRange(TSPoint start, TSPoint end) {
    has_point_range = true;
    point_range_start = start;
    point_range_end = end;
}

void TreeSitterQuery::setMaxStartDepth(uint32_t depth) {
    has_max_start_depth = true;
    max_start_depth = depth;
}

void TreeSitterQuery::clearByteRange() {
    has_byte_range = false;
}

void TreeSitterQuery::clearPointRange() {
    has_point_range = false;
}
