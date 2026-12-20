#include "markdown_utils.hpp"
#include "duck_block_vocabulary.hpp"
#include <mutex>
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/exception.hpp"
#include "utf8proc.hpp"
#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <map>

// Include actual Markdown parser headers
#include <cmark-gfm.h>
#include <cmark-gfm-extension_api.h>
#include <cmark-gfm-core-extensions.h>

namespace duckdb {

using Vocab = DuckBlockVocabulary;

namespace markdown_utils {

//===--------------------------------------------------------------------===//
// Linear (non-backtracking) scanners
//
// These replace hand-rolled std::regex patterns that ran over untrusted,
// potentially large input. libstdc++'s std::regex recurses while matching
// greedy quantifiers, so a long run with no terminator (e.g. an unclosed
// frontmatter block, a giant table line, or a long unterminated "[") could
// overflow the stack and SIGSEGV the whole DuckDB process. A stack overflow
// is not a catchable C++ exception, so the scalar functions' try/catch did
// not help. Every scanner below runs in O(n) with bounded stack usage.
//===--------------------------------------------------------------------===//

// Result of locating a leading frontmatter block.
struct FrontmatterMatch {
	bool found = false;
	size_t body_start = 0;  // offset of first byte of the frontmatter body
	size_t body_len = 0;    // length of the body (delimiters excluded)
	size_t after_close = 0; // offset just past the closing delimiter
	char delimiter = '-';   // '-' for YAML (---), '+' for TOML (+++)
};

// A leading UTF-8 BOM (EF BB BF) is an encoding marker, not content. cmark
// skips it, so every cmark-backed extractor here was always immune; the linear
// scanners in this file have to skip it explicitly or they disagree with cmark
// on the very same document -- a BOM-prefixed post silently got no frontmatter
// and no tags (#21). Returns the offset of the first content byte.
static size_t SkipBOM(const std::string &s) {
	if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB &&
	    static_cast<unsigned char>(s[2]) == 0xBF) {
		return 3;
	}
	return 0;
}

// True when s[line, line_end) is a frontmatter fence line: exactly three of the
// delimiter character, then nothing but spaces or tabs. `line_end` excludes the
// line's own '\n' and any '\r' before it.
//
// BOTH ends of the block go through this one predicate, which is the point. They
// used to be written separately and disagreed in both directions (#21):
//
//   The CLOSE was a three-character prefix compare on the bytes after a '\n',
//   with nothing checked after it, so any line merely BEGINNING with the fence
//   closed the block. `----` -- a four-dash rule, or the setext underline that
//   makes the line above it an <h2> -- closed a `---` block, and because the
//   scan then resumed three bytes in, the surplus '-' was spliced onto the front
//   of the body, where cmark read it as a list bullet and manufactured an empty
//   list and list_item out of nothing.
//
//   The OPEN demanded a bare fence and rejected a trailing space, which Jekyll
//   (`\A---\s*\n`), gray-matter and python-frontmatter all accept. An invisible
//   space after the opening `---` therefore turned the whole block into body
//   content: `--- \ntitle: x\n---` came back as a thematic break followed by a
//   setext heading whose text is "title: x". The metadata was not merely
//   unparsed, it was silently reclassified as prose.
//
// Exactly three is deliberate, and follows Jekyll, whose
// `\A(---\s*\n.*?\n?)^((---|\.\.\.)\s*$\n?)`m rejects a four-dash line at BOTH
// ends. The other readers were MEASURED rather than assumed (2026-09-07) and
// they do not agree with each other, so "what everyone does" was not available
// as a rule: gray-matter rejects `----` at the open with an explicit guard but
// closes on a bare `str.indexOf('\n---')`, so there `----` DOES close a block
// and leaves the surplus '-' at the head of the content -- precisely the bug
// fixed here. python-frontmatter's boundary is `^-{3,}\s*$`, which takes `----`
// at both ends. Strict-three is the only one of the three that cannot silently
// mangle a body, and it is what duckdb_yaml's read_yaml_frontmatter enforces,
// so the two extensions answer the same about the same file.
static bool IsFenceRun(const std::string &s, size_t line, size_t line_end, char d) {
	if (line_end - line < 3 || s[line] != d || s[line + 1] != d || s[line + 2] != d) {
		return false;
	}
	size_t q = line + 3;
	while (q < line_end && (s[q] == ' ' || s[q] == '\t')) {
		q++;
	}
	return q == line_end;
}

// `...` is YAML's document-END marker. Jekyll closes a `---` block on it
// (`(---|\.\.\.)` above) and so does duckdb_yaml's ExtractFrontmatter, which
// has accepted it all along. This reader did not, so a file closed that way was
// frontmatter to one extension and prose to the other -- and the README points
// users at both over the same file (`read_yaml_frontmatter`, and
// `yaml(md_extract_frontmatter(content))` for the in-process seam). It never
// OPENS a block, and it has no meaning in a `+++` TOML block, hence the flag
// and the `d == '-'` guard.
static bool IsFrontmatterFenceLine(const std::string &s, size_t line, size_t line_end, char d,
                                   bool allow_document_end) {
	return IsFenceRun(s, line, line_end, d) || (allow_document_end && d == '-' && IsFenceRun(s, line, line_end, '.'));
}

// Linear replacement for R"(^(---|\+\+\+)[ \t]*\r?\n([\s\S]*?)\r?\n?(\1|\.\.\.)[ \t]*$)",
// with the `...` alternative live only for the `---` dialect. Requires the
// document to open with a fence line, then finds the earliest following fence
// line. Returns the body between them. O(n), no recursion.
//
// `+++` is TOML frontmatter, which Hugo emits by default. It was not recognised
// until 2026-09-01, and the failure was not a missing feature -- it was silent
// CORRUPTION. Unrecognised, the fence fell through to cmark as ordinary prose,
// where softbreak-renders-as-space is correct, so a round-trip flattened
//     +++\ntitle = "x"\ntags = ["a"]\n+++
// into one line. TOML is line-oriented, so the result is no longer parseable by
// anything: the fields are not merely misfiled, they are unrecoverable.
static FrontmatterMatch FindFrontmatterDelimited(const std::string &s, char d) {
	FrontmatterMatch m;
	m.delimiter = d;

	// Opening fence: an optional BOM, then a line that is exactly the fence.
	const size_t b = SkipBOM(s);
	const size_t open_eol = s.find('\n', b);
	if (open_eol == std::string::npos) {
		return m; // a single unterminated line cannot open a block
	}
	size_t open_end = open_eol;
	if (open_end > b && s[open_end - 1] == '\r') {
		open_end--;
	}
	if (!IsFrontmatterFenceLine(s, b, open_end, d, /*allow_document_end=*/false)) {
		return m;
	}
	const size_t body_start = open_eol + 1;

	// Closing fence: the first following line that is exactly the fence. The scan
	// steps line by line from body_start, so the FIRST body line is itself a
	// candidate -- and that is what makes an EMPTY block match.
	//
	// The previous scan looked for a '\n' immediately followed by the fence,
	// starting at body_start. For `---\n---` the '\n' that precedes the closing
	// fence IS the one that terminated the OPENING fence, one byte before
	// body_start, so it was never examined and the block was reported as absent.
	// Jekyll requires exactly that block at the head of a file for the file to be
	// processed at all, and Hugo's `+++\n+++` has the same shape. Reported absent,
	// both fences fell through to cmark: `---\n---` became two thematic breaks and
	// `+++\n+++` became a paragraph of literal plus signs, so the fences leaked
	// into the document body and no metadata block was ever emitted (#21).
	size_t line = body_start;
	while (line <= s.size()) {
		const size_t eol = s.find('\n', line);
		const size_t line_end = (eol == std::string::npos) ? s.size() : eol;
		size_t content_end = line_end;
		if (content_end > line && s[content_end - 1] == '\r') {
			content_end--;
		}
		if (IsFrontmatterFenceLine(s, line, content_end, d, /*allow_document_end=*/true)) {
			// The body ends before the newline separating it from this fence line.
			// When the fence IS the first body line the body is empty, and the two
			// offsets coincide -- do not step back past body_start.
			size_t body_end = line;
			if (body_end > body_start) {
				body_end--; // the '\n' that ended the last body line
				if (body_end > body_start && s[body_end - 1] == '\r') {
					body_end--;
				}
			}
			m.found = true;
			m.body_start = body_start;
			m.body_len = body_end - body_start;
			// Past the whole closing fence LINE, trailing whitespace included, so a
			// fence written `--- ` does not leave that space behind as the body's
			// first line.
			m.after_close = line_end;
			return m;
		}
		if (eol == std::string::npos) {
			break;
		}
		line = eol + 1;
	}
	return m;
}

// YAML first: `---` is by far the common case, and a document cannot open with
// both fences, so the order is a cost question rather than a precedence one.
static FrontmatterMatch FindFrontmatter(const std::string &s) {
	auto m = FindFrontmatterDelimited(s, '-');
	if (m.found) {
		return m;
	}
	return FindFrontmatterDelimited(s, '+');
}

// JSON-escape a string per RFC 8259 for `encoding='json'` block content: the named short
// escapes plus \u00XX for any remaining control character (< 0x20). Previously two divergent
// copies existed — the table-cell path escaped only " \ \n, so a literal tab/CR in a cell
// produced invalid JSON (issue #21). Single source of truth avoids that.
static std::string EscapeJSONString(const std::string &s) {
	static const char *kHex = "0123456789abcdef";
	std::string out;
	out.reserve(s.size() + 8);
	for (unsigned char c : s) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		case '\b':
			out += "\\b";
			break;
		case '\f':
			out += "\\f";
			break;
		default:
			if (c < 0x20) {
				out += "\\u00";
				out += kHex[(c >> 4) & 0xF];
				out += kHex[c & 0xF];
			} else {
				out += static_cast<char>(c);
			}
		}
	}
	return out;
}

// NOTE: the hand-rolled pipe-table line scanner that used to live here
// (IsPipeTableLine / IsSeparatorLine / SplitTableCells) was retired in favour
// of cmark-gfm's table extension -- see ExtractTables below (#21).
// TrimWhitespace stays: frontmatter parsing, wikilinks, tags and code-fence
// info strings all still use it.

// cmark-gfm's core-extension registration is NOT thread-safe: it allocates node
// flag bits from a global counter, and two threads entering it at once fail with
// "flag initialization error in cmark_register_node_flag". It was called on every
// parse, from three sites, unguarded -- and DuckDB parallelises across rows, so a
// query parsing several documents raced. Measured at 4 failures in 12 runs of a
// nine-row query: intermittent, so it passed every single-document test forever.
//
// Registering exactly once, before any parse can proceed, is what cmark-gfm's own
// documentation requires. std::call_once also gives the memory barrier, so a
// thread that observes registration as done observes the registrations too.
static void EnsureCmarkExtensionsRegistered() {
	static std::once_flag cmark_extensions_once;
	std::call_once(cmark_extensions_once, [] { cmark_gfm_core_extensions_ensure_registered(); });
}

//===--------------------------------------------------------------------===//
// Core Conversion Functions
//===--------------------------------------------------------------------===//

std::string MarkdownToHTML(const std::string &markdown_str, MarkdownFlavor flavor) {
	if (markdown_str.empty()) {
		return "";
	}

	// Same defect as MarkdownToText (#56), with a worse consequence: in HTML the
	// fences do not vanish, they render. The block came out as `<hr />` plus an
	// `<h2>` holding the metadata -- so this did not merely leak text, it
	// FABRICATED A HEADING out of document metadata, and a heading is structure.
	// Fed back through html_to_duck_blocks that heading returns as a block,
	// promoting kind='value' metadata into kind='block' content. No mainstream
	// renderer does this: Jekyll and Hugo consume the block, GitHub renders it
	// as a table; none of them underline it into a heading.
	const std::string content = StripFrontmatter(markdown_str);
	if (content.empty()) {
		return "";
	}

	// Initialize cmark-gfm
	EnsureCmarkExtensionsRegistered();

	// Parse options based on flavor
	int options = CMARK_OPT_DEFAULT;
	if (flavor == MarkdownFlavor::GFM) {
		options |= CMARK_OPT_GITHUB_PRE_LANG;
	}

	// Parse the markdown document
	cmark_parser *parser = cmark_parser_new(options);

	if (flavor == MarkdownFlavor::GFM) {
		// Add GitHub extensions
		cmark_syntax_extension *table_extension = cmark_find_syntax_extension("table");
		cmark_syntax_extension *strikethrough_extension = cmark_find_syntax_extension("strikethrough");
		cmark_syntax_extension *autolink_extension = cmark_find_syntax_extension("autolink");
		cmark_syntax_extension *tagfilter_extension = cmark_find_syntax_extension("tagfilter");
		cmark_syntax_extension *tasklist_extension = cmark_find_syntax_extension("tasklist");

		if (table_extension)
			cmark_parser_attach_syntax_extension(parser, table_extension);
		if (strikethrough_extension)
			cmark_parser_attach_syntax_extension(parser, strikethrough_extension);
		if (autolink_extension)
			cmark_parser_attach_syntax_extension(parser, autolink_extension);
		if (tagfilter_extension)
			cmark_parser_attach_syntax_extension(parser, tagfilter_extension);
		if (tasklist_extension)
			cmark_parser_attach_syntax_extension(parser, tasklist_extension);
	}

	// Feed the input to the parser
	cmark_parser_feed(parser, content.c_str(), content.length());

	// Parse and render
	cmark_node *doc = cmark_parser_finish(parser);
	char *html = cmark_render_html(doc, options, nullptr);

	// cmark can return NULL on allocation failure; guard against constructing
	// a std::string from a NULL pointer (undefined behaviour).
	std::string result(html ? html : "");

	// Clean up
	free(html);
	cmark_node_free(doc);
	cmark_parser_free(parser);

	return result;
}

std::string MarkdownToText(const std::string &markdown_str) {
	if (markdown_str.empty()) {
		return "";
	}

	// Strip frontmatter before parsing. cmark has never heard of frontmatter, so
	// it reads the block as CommonMark -- thematic break, paragraph, setext
	// underline -- and rendering to plain text then drops the fences and KEEPS
	// the keys, reintroducing document metadata as body prose (#56). Sharing
	// StripFrontmatter is the point: this function now agrees with
	// ExtractMetadata, read_markdown and sections about what a block is, rather
	// than holding the only dissenting opinion in the extension.
	const std::string content = StripFrontmatter(markdown_str);
	if (content.empty()) {
		return "";
	}

	// Parse the markdown document
	cmark_parser *parser = cmark_parser_new(CMARK_OPT_DEFAULT);
	cmark_parser_feed(parser, content.c_str(), content.length());
	cmark_node *doc = cmark_parser_finish(parser);

	// Render as plain text
	char *text = cmark_render_plaintext(doc, CMARK_OPT_DEFAULT, 0);

	// Guard against a NULL return (see MarkdownToHTML).
	std::string result(text ? text : "");

	// Clean up
	free(text);
	cmark_node_free(doc);
	cmark_parser_free(parser);

	return result;
}

MarkdownMetadata ExtractMetadata(const std::string &markdown_str) {
	MarkdownMetadata metadata;

	// Locate a leading YAML-style frontmatter block with a linear scanner
	// (see FindFrontmatter) instead of a backtracking std::regex.
	auto fm = FindFrontmatter(markdown_str);
	if (fm.found) {
		std::string fm_content = markdown_str.substr(fm.body_start, fm.body_len);

		// Line-split key/value, NOT a parser -- see README. The separator follows
		// the fence: YAML writes `key: value`, TOML writes `key = value`. Splitting
		// TOML on ':' matched nothing and returned an empty map, which reads as
		// "this document has no metadata" rather than "this reader does not split
		// this dialect".
		const char separator = (fm.delimiter == '+') ? '=' : ':';
		std::istringstream stream(fm_content);
		std::string line;
		while (std::getline(stream, line)) {
			auto colon_pos = line.find(separator);
			if (colon_pos != std::string::npos) {
				std::string key = line.substr(0, colon_pos);
				std::string value = line.substr(colon_pos + 1);
				TrimWhitespace(key);
				TrimWhitespace(value);

				// Remove surrounding quotes if present (guard against empty value)
				if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
					value = value.substr(1, value.length() - 2);
				}

				// Store all fields in custom_fields map
				// No special handling - let users access any field uniformly
				metadata.custom_fields[key] = value;
			}
		}
	}

	return metadata;
}

std::string ExtractRawFrontmatter(const std::string &markdown_str) {
	// Linear scan (see FindFrontmatter) instead of a backtracking std::regex.
	auto fm = FindFrontmatter(markdown_str);
	if (fm.found) {
		return markdown_str.substr(fm.body_start, fm.body_len);
	}
	return "";
}

std::string StripFrontmatter(const std::string &markdown_str) {
	// Linear scan (see FindFrontmatter) instead of a backtracking std::regex.
	// Faithful to R"(^---\r?\n[\s\S]*?\r?\n---\r?\n*)": strip through the closing
	// "---" plus a single optional '\r' and any following '\n' characters.
	auto fm = FindFrontmatter(markdown_str);
	if (!fm.found) {
		return markdown_str; // no frontmatter at start, return original
	}
	size_t end = fm.after_close;
	if (end < markdown_str.size() && markdown_str[end] == '\r') {
		end++;
	}
	while (end < markdown_str.size() && markdown_str[end] == '\n') {
		end++;
	}
	return markdown_str.substr(end);
}

// Frontmatter removed, line numbering preserved.
//
// Plain StripFrontmatter renumbers the body from 1, so a link on line 8 of the
// real file comes back reported at line 3 and the caller cannot find it again.
// Padding the removed region with its own newline count keeps every line_number
// pointing at the original document. Byte offsets still move; nothing downstream
// reports those.
//
// md_stats deliberately uses the PLAIN form instead: its line_count is a
// measurement OF the body, and padding would re-inflate the very count #58 fixes.
std::string StripFrontmatterKeepLines(const std::string &markdown_str) {
	auto fm = FindFrontmatter(markdown_str);
	if (!fm.found) {
		return markdown_str;
	}
	size_t end = fm.after_close;
	if (end < markdown_str.size() && markdown_str[end] == '\r') {
		end++;
	}
	while (end < markdown_str.size() && markdown_str[end] == '\n') {
		end++;
	}
	const auto removed = static_cast<size_t>(
	    std::count(markdown_str.begin(), markdown_str.begin() + static_cast<std::ptrdiff_t>(end), '\n'));
	return std::string(removed, '\n') + markdown_str.substr(end);
}

Value MetadataToMap(const MarkdownMetadata &metadata) {
	// Build lists of keys and values for MAP construction
	vector<Value> keys;
	vector<Value> values;

	for (const auto &field : metadata.custom_fields) {
		keys.push_back(Value(field.first));
		values.push_back(Value(field.second));
	}

	return Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys), std::move(values));
}

// Structural counts taken from cmark's AST, for CalculateStats(..., exact=true).
// Parsed with CMARK_OPT_DEFAULT and no extensions registered, which is exactly
// what ExtractLinks and ExtractCodeBlocks do -- that is the point: in exact mode
// md_stats must agree with md_extract_links / md_extract_code_blocks rather than
// give a second opinion on the same document.
static void CountStructuralNodes(const std::string &markdown_str, MarkdownStats &stats) {
	stats.heading_count = 0;
	stats.code_block_count = 0;
	stats.link_count = 0;
	if (markdown_str.empty()) {
		return;
	}

	cmark_parser *parser = cmark_parser_new(CMARK_OPT_DEFAULT);
	cmark_parser_feed(parser, markdown_str.c_str(), markdown_str.length());
	cmark_node *doc = cmark_parser_finish(parser);
	cmark_iter *iter = cmark_iter_new(doc);

	cmark_event_type ev_type;
	while ((ev_type = cmark_iter_next(iter)) != CMARK_EVENT_DONE) {
		if (ev_type != CMARK_EVENT_ENTER) {
			continue;
		}
		switch (cmark_node_get_type(cmark_iter_get_node(iter))) {
		case CMARK_NODE_HEADING:
			stats.heading_count++;
			break;
		case CMARK_NODE_CODE_BLOCK:
			stats.code_block_count++;
			break;
		case CMARK_NODE_LINK:
			// Deliberately not CMARK_NODE_IMAGE: an image is not a link. The
			// scanner counting them was one of the divergences in #21.
			stats.link_count++;
			break;
		default:
			break;
		}
	}

	cmark_iter_free(iter);
	cmark_node_free(doc);
	cmark_parser_free(parser);
}

MarkdownStats CalculateStats(const std::string &markdown_str_in, bool exact) {
	MarkdownStats stats = {};

	// Skip a leading BOM before counting anything: it is an encoding marker,
	// not a character of the document, and cmark does not see it either. Only
	// copies when a BOM is actually present (#21).
	const size_t bom = SkipBOM(markdown_str_in);
	const std::string bom_stripped = bom ? markdown_str_in.substr(bom) : std::string();
	const std::string &after_bom = bom ? bom_stripped : markdown_str_in;

	// #58: frontmatter is document METADATA, not body prose. Counting it made
	// word_count/char_count/line_count -- and reading_time_minutes, derived from
	// word_count -- wrong by the size of the metadata block. The PLAIN strip is
	// correct here: these are measurements of the body, so the padded variant
	// would re-inflate line_count. One point covers everything below, including
	// CountStructuralNodes (its only caller), which keeps md_stats(doc, true)
	// agreeing with md_extract_links / md_extract_code_blocks.
	const std::string markdown_str = StripFrontmatter(after_bom);

	// Word count (approximate)
	std::istringstream stream(markdown_str);
	std::string word;
	while (stream >> word) {
		stats.word_count++;
	}

	stats.char_count = markdown_str.length();
	stats.line_count = static_cast<idx_t>(std::count(markdown_str.begin(), markdown_str.end(), '\n')) + 1;

	// Exact mode: the three structural counts come from cmark's AST instead of
	// the scanners below. Everything above (word/char/line) is textual and the
	// same either way; reading_time_minutes is derived from word_count at the
	// end, so it is unaffected too.
	if (exact) {
		CountStructuralNodes(markdown_str, stats);
		stats.reading_time_minutes = static_cast<double>(stats.word_count) / 200.0;
		return stats;
	}

	// Count headings (#17: this previously returned 0 unless the document *opened* with a
	// heading — a single-pass `^#{1,6}` only anchors at string start). Scan line-by-line,
	// skipping fenced code blocks. Regex-free, matching this file's linear-scanning
	// convention (#22, ReDoS hardening).
	stats.heading_count = 0;
	{
		std::istringstream heading_stream(markdown_str);
		std::string heading_line;
		bool in_fence = false;
		while (std::getline(heading_stream, heading_line)) {
			// Fence toggle: optional leading whitespace then ``` or ~~~.
			size_t p = 0;
			while (p < heading_line.size() && (heading_line[p] == ' ' || heading_line[p] == '\t')) {
				p++;
			}
			if (heading_line.compare(p, 3, "```") == 0 || heading_line.compare(p, 3, "~~~") == 0) {
				in_fence = !in_fence;
				continue;
			}
			if (in_fence) {
				continue;
			}
			// Heading line: 1-6 '#' at column 0 then a space or tab.
			size_t h = 0;
			while (h < heading_line.size() && heading_line[h] == '#') {
				h++;
			}
			if (h >= 1 && h <= 6 && h < heading_line.size() && (heading_line[h] == ' ' || heading_line[h] == '\t')) {
				stats.heading_count++;
			}
		}
	}

	// Count code fences ("```"); pairs of fences == code blocks.
	{
		idx_t fence_count = 0;
		size_t pos = 0;
		while ((pos = markdown_str.find("```", pos)) != std::string::npos) {
			fence_count++;
			pos += 3;
		}
		stats.code_block_count = fence_count / 2; // Opening and closing
	}

	// Count inline links. Linear replacement for R"(\[([^\]]+)\]\([^)]+\))":
	// non-overlapping "[" non-"]"+ "]" "(" non-")"+ ")".
	stats.link_count = 0;
	{
		const std::string &s = markdown_str;
		size_t i = 0;
		size_t n = s.size();
		while (i < n) {
			if (s[i] != '[') {
				i++;
				continue;
			}
			size_t j = i + 1;
			while (j < n && s[j] != ']') {
				j++;
			}
			if (j >= n || j == i + 1) { // no closing ']' or empty label
				i++;
				continue;
			}
			if (j + 1 >= n || s[j + 1] != '(') {
				i++;
				continue;
			}
			size_t k = j + 2;
			while (k < n && s[k] != ')') {
				k++;
			}
			if (k >= n || k == j + 2) { // no closing ')' or empty target
				i++;
				continue;
			}
			stats.link_count++;
			i = k + 1; // non-overlapping: resume past the match
		}
	}

	// Estimate reading time (200 words per minute average)
	stats.reading_time_minutes = static_cast<double>(stats.word_count) / 200.0;

	return stats;
}

//===--------------------------------------------------------------------===//
// Section Parsing
//===--------------------------------------------------------------------===//

std::string GenerateSectionId(const std::string &heading_text,
                              const std::unordered_map<std::string, int32_t> &id_counts) {
	// #111: pandoc's auto_identifiers rule (non-GFM), shared by every duck_blocks reader
	// (markdown, webbed, panduck, dmb; decided by Teague 2026-11-14), so section ids,
	// links and anchors agree across formats. In pandoc's order:
	//   1. lowercase, per code point, across Unicode (utf8proc's simple mapping);
	//   2. keep letters (L*) and numbers (N*) of any script, '_', '-' and '.', as
	//      Haskell's isAlphaNum; whitespace (Zs and \t..\r, as Haskell's isSpace)
	//      separates words; everything else, combining marks included, is dropped;
	//   3. join the words with '-' (a hyphen in the text stays: "a -- b" -> "a----b");
	//   4. drop everything before the first letter ("3. Applications" -> "applications");
	//   5. an empty result is "section".
	// It replaces an ASCII-only [a-z0-9_-] rule that turned "Café" into "caf" and "日本"
	// into "". The scan is linear, as the regex-free version before it was. Invalid
	// UTF-8 bytes are skipped.
	std::string id;
	{
		bool seen_letter = false;
		bool pending_sep = false;
		auto bytes = reinterpret_cast<const utf8proc_uint8_t *>(heading_text.data());
		utf8proc_ssize_t len = static_cast<utf8proc_ssize_t>(heading_text.size());
		for (utf8proc_ssize_t i = 0; i < len;) {
			utf8proc_int32_t cp = 0;
			utf8proc_ssize_t n = utf8proc_iterate(bytes + i, len - i, &cp);
			if (n <= 0) {
				i++;
				continue;
			}
			i += n;
			cp = utf8proc_tolower(cp);
			utf8proc_category_t cat = utf8proc_category(cp);
			if (cat == UTF8PROC_CATEGORY_ZS || (cp >= 0x09 && cp <= 0x0D)) {
				pending_sep = seen_letter;
				continue;
			}
			bool letter = cat >= UTF8PROC_CATEGORY_LU && cat <= UTF8PROC_CATEGORY_LO;
			bool number = cat >= UTF8PROC_CATEGORY_ND && cat <= UTF8PROC_CATEGORY_NO;
			if (!letter && !number && cp != '_' && cp != '-' && cp != '.') {
				continue;
			}
			if (!seen_letter) {
				if (!letter) {
					continue;
				}
				seen_letter = true;
			}
			if (pending_sep) {
				id += '-';
				pending_sep = false;
			}
			utf8proc_uint8_t buf[4];
			utf8proc_ssize_t w = utf8proc_encode_char(cp, buf);
			id.append(reinterpret_cast<const char *>(buf), static_cast<size_t>(w));
		}
		if (id.empty()) {
			id = "section";
		}
	}

	// Handle duplicates
	auto it = id_counts.find(id);
	if (it != id_counts.end() && it->second > 0) {
		id += "-" + std::to_string(it->second);
	}

	return id;
}

std::vector<MarkdownSection> ParseSections(const std::string &markdown_str, int32_t min_level, int32_t max_level,
                                           bool include_content, const std::string &content_mode,
                                           idx_t max_content_length) {
	// Use the new cmark-based ExtractSections function instead of regex parsing
	return ExtractSections(markdown_str, min_level, max_level, include_content, content_mode, max_content_length);
}

std::vector<MarkdownSection> ExtractHeadings(const std::string &markdown_str, int32_t max_level) {
	return ParseSections(markdown_str, 1, max_level, false, "minimal", 0);
}

std::string ExtractSection(const std::string &markdown_str, const std::string &section_id, bool include_subsections) {
	// Parse sections with content using appropriate mode
	const std::string mode = include_subsections ? "full" : "minimal";
	auto sections = ParseSections(markdown_str, 1, 6, true, mode, 0);

	for (const auto &section : sections) {
		if (section.id == section_id) {
			return section.content;
		}
	}

	return ""; // Section not found
}

//===--------------------------------------------------------------------===//
// Content Extraction
//===--------------------------------------------------------------------===//

std::vector<CodeBlock> ExtractCodeBlocks(const std::string &markdown_str_in, const std::string &language_filter) {
	std::vector<CodeBlock> code_blocks;

	if (markdown_str_in.empty()) {
		return code_blocks;
	}
	// #58: frontmatter is document metadata, not body content. KeepLines pads the
	// removed region with newlines so line_number still points at the original
	// document rather than at the body's own numbering.
	const std::string markdown_str = StripFrontmatterKeepLines(markdown_str_in);

	// Parse with cmark-gfm
	cmark_parser *parser = cmark_parser_new(CMARK_OPT_DEFAULT);
	cmark_parser_feed(parser, markdown_str.c_str(), markdown_str.length());
	cmark_node *doc = cmark_parser_finish(parser);

	// Walk the AST looking for code block nodes
	cmark_iter *iter = cmark_iter_new(doc);
	cmark_event_type ev_type;

	while ((ev_type = cmark_iter_next(iter)) != CMARK_EVENT_DONE) {
		cmark_node *cur = cmark_iter_get_node(iter);

		if (ev_type == CMARK_EVENT_ENTER && cmark_node_get_type(cur) == CMARK_NODE_CODE_BLOCK) {
			CodeBlock block;

			// Get code block properties
			const char *info = cmark_node_get_fence_info(cur);
			const char *literal = cmark_node_get_literal(cur);

			block.info_string = info ? info : "";
			block.code = literal ? literal : "";
			block.line_number = cmark_node_get_start_line(cur);

			// Extract language from info string (first word)
			std::string language;
			if (!block.info_string.empty()) {
				size_t space_pos = block.info_string.find(' ');
				if (space_pos != std::string::npos) {
					language = block.info_string.substr(0, space_pos);
				} else {
					language = block.info_string;
				}

				// Trim whitespace
				TrimWhitespace(language);
			}
			block.language = language;

			// Apply language filter if specified
			if (language_filter.empty() || StringUtil::Lower(block.language) == StringUtil::Lower(language_filter)) {
				code_blocks.push_back(block);
			}
		}
	}

	// Cleanup
	cmark_iter_free(iter);
	cmark_node_free(doc);
	cmark_parser_free(parser);

	return code_blocks;
}

std::vector<MarkdownSection> ExtractSections(const std::string &markdown_str, int32_t min_level, int32_t max_level,
                                             bool include_content, const std::string &content_mode,
                                             idx_t max_content_length) {
	std::vector<MarkdownSection> sections;
	std::unordered_map<std::string, int32_t> id_counts;
	std::unordered_set<std::string> used_ids;

	if (markdown_str.empty()) {
		return sections;
	}

	// Strip frontmatter before parsing - cmark-gfm interprets --- as setext heading
	std::string content = StripFrontmatter(markdown_str);

	// Default max_content_length for smart mode
	idx_t effective_max_length = max_content_length > 0 ? max_content_length : 2000;

	// RAII wrapper for cmark resources
	struct CMarkRAII {
		cmark_parser *parser = nullptr;
		cmark_node *doc = nullptr;
		cmark_iter *iter = nullptr;

		CMarkRAII() {
			parser = cmark_parser_new(CMARK_OPT_DEFAULT);
			if (!parser)
				throw std::runtime_error("Failed to create cmark parser");
		}

		~CMarkRAII() {
			if (iter)
				cmark_iter_free(iter);
			if (doc)
				cmark_node_free(doc);
			if (parser)
				cmark_parser_free(parser);
		}

		// Delete copy constructor and assignment
		CMarkRAII(const CMarkRAII &) = delete;
		CMarkRAII &operator=(const CMarkRAII &) = delete;
	};

	CMarkRAII cmark;

	// Parse with cmark-gfm (using content with frontmatter stripped)
	cmark_parser_feed(cmark.parser, content.c_str(), content.length());
	cmark.doc = cmark_parser_finish(cmark.parser);
	if (!cmark.doc) {
		throw std::runtime_error("Failed to parse markdown document");
	}

	// Walk the AST looking for heading nodes
	cmark.iter = cmark_iter_new(cmark.doc);
	if (!cmark.iter) {
		throw std::runtime_error("Failed to create cmark iterator");
	}

	cmark_event_type ev_type;
	std::vector<cmark_node *> heading_nodes;
	std::vector<int32_t> heading_levels; // Track levels for all headings

	// First pass: collect all heading nodes (including those outside min/max range for reference)
	while ((ev_type = cmark_iter_next(cmark.iter)) != CMARK_EVENT_DONE) {
		cmark_node *cur = cmark_iter_get_node(cmark.iter);

		if (ev_type == CMARK_EVENT_ENTER && cmark_node_get_type(cur) == CMARK_NODE_HEADING) {
			int32_t level = cmark_node_get_heading_level(cur);
			heading_nodes.push_back(cur);
			heading_levels.push_back(level);
		}
	}

	// Second pass: process headings and extract content
	for (size_t i = 0; i < heading_nodes.size(); ++i) {
		cmark_node *heading = heading_nodes[i];
		int32_t level = heading_levels[i];

		// Skip headings outside the requested range
		if (level < min_level || level > max_level) {
			continue;
		}

		MarkdownSection section;

		// Get heading properties
		section.level = level;
		section.start_line = cmark_node_get_start_line(heading);
		section.end_line = cmark_node_get_end_line(heading);

		// Extract heading text by rendering to plain text
		// This handles all inline elements: code, emphasis, strong, links, etc.
		char *rendered_title = cmark_render_plaintext(heading, CMARK_OPT_DEFAULT, 0);
		std::string title_text;
		if (rendered_title) {
			title_text = rendered_title;
			free(rendered_title);
			// Remove trailing newline that cmark adds
			while (!title_text.empty() && (title_text.back() == '\n' || title_text.back() == '\r')) {
				title_text.pop_back();
			}
		}

		section.title = title_text;

		// Generate stable ID
		// The bare slug is counted: the de-duplicated one (`dup-1`) would be counted
		// as a slug of its own, and a third `dup` would read `dup-1-1` (#112).
		// An id already given to a section is skipped, so a title that slugs to `dup-1` after
		// two `dup` sections does not repeat it (#138).
		const std::unordered_map<std::string, int32_t> no_counts;
		std::string base_id = GenerateSectionId(section.title, no_counts);
		int32_t n = id_counts[base_id]++;
		section.id = n > 0 ? base_id + "-" + std::to_string(n) : base_id;
		while (!used_ids.insert(section.id).second) {
			section.id = base_id + "-" + std::to_string(++n);
		}

		// Find parent section and build section path
		section.parent_id = "";
		section.section_path = section.id;
		for (int j = static_cast<int>(sections.size()) - 1; j >= 0; --j) {
			if (sections[j].level < section.level) {
				section.parent_id = sections[j].id;
				section.section_path = sections[j].section_path + "/" + section.id;
				break;
			}
		}

		// Find the stopping point based on content_mode (needed for end_line and content extraction)
		cmark_node *stop_node = nullptr;
		idx_t stop_line = 0;

		for (size_t j = i + 1; j < heading_nodes.size(); ++j) {
			int32_t next_level = heading_levels[j];

			if (content_mode == "minimal") {
				// Stop at ANY next heading
				stop_node = heading_nodes[j];
				stop_line = cmark_node_get_start_line(stop_node) - 1;
				break;
			} else {
				// "full" or "smart": stop at same-or-higher level heading
				if (next_level <= section.level) {
					stop_node = heading_nodes[j];
					stop_line = cmark_node_get_start_line(stop_node) - 1;
					break;
				}
			}
		}

		// Update end_line based on stop point or document end for last section
		if (stop_line > 0) {
			section.end_line = stop_line;
		} else {
			// No next heading found — extend to end of document
			idx_t doc_end = cmark_node_get_end_line(cmark.doc);
			if (doc_end > section.end_line) {
				section.end_line = doc_end;
			}
		}

		// Extract content if requested
		if (include_content) {
			// Extract content by walking through nodes
			std::string content_text;
			std::string immediate_content; // Content before first subsection (for smart mode)
			std::vector<std::pair<std::string, idx_t>> subsection_refs; // (id, line_count) for smart mode
			bool found_subsection = false;
			cmark_node *current = cmark_node_next(heading);

			while (current) {
				cmark_node_type node_type = cmark_node_get_type(current);

				// Check stopping conditions based on mode
				if (node_type == CMARK_NODE_HEADING) {
					int32_t current_level = cmark_node_get_heading_level(current);

					if (content_mode == "minimal") {
						// Stop at any heading
						break;
					} else if (current_level <= section.level) {
						// Stop at same-or-higher level for full/smart
						break;
					} else if (content_mode == "smart" && !found_subsection) {
						// First subsection in smart mode - save immediate content
						immediate_content = content_text;
						found_subsection = true;
					}
				}

				if (current == stop_node) {
					break;
				}

				// Convert this node back to markdown text
				char *rendered = cmark_render_commonmark(current, CMARK_OPT_DEFAULT, 0);
				if (rendered) {
					content_text += rendered;
					free(rendered);
				}

				current = cmark_node_next(current);
			}

			// Apply smart mode truncation if needed
			if (content_mode == "smart" && content_text.length() > effective_max_length) {
				// Build smart content with subsection references
				std::string smart_content;

				if (!immediate_content.empty()) {
					smart_content = immediate_content;
				} else {
					// Truncate at max_length with indicator
					smart_content = content_text.substr(0, effective_max_length);
					// Find last complete word/line
					size_t last_newline = smart_content.rfind('\n');
					if (last_newline != std::string::npos && last_newline > effective_max_length / 2) {
						smart_content = smart_content.substr(0, last_newline);
					}
				}

				// Add subsection references
				for (size_t j = i + 1; j < heading_nodes.size(); ++j) {
					int32_t sub_level = heading_levels[j];
					if (sub_level <= section.level) {
						break; // Reached end of subsections
					}
					if (sub_level == section.level + 1) {
						// Direct child subsection
						char *sub_title = cmark_render_plaintext(heading_nodes[j], CMARK_OPT_DEFAULT, 0);
						if (sub_title) {
							std::string sub_title_str = sub_title;
							free(sub_title);
							while (!sub_title_str.empty() &&
							       (sub_title_str.back() == '\n' || sub_title_str.back() == '\r')) {
								sub_title_str.pop_back();
							}
							std::string sub_id = GenerateSectionId(sub_title_str, id_counts);
							smart_content += "\n... (see #" + sub_id + ")\n";
						}
					}
				}

				section.content = smart_content;
			} else {
				section.content = content_text;
			}
		}

		sections.push_back(section);
	}

	return sections;
}

//===--------------------------------------------------------------------===//
// Block-Level Document Parsing
//===--------------------------------------------------------------------===//

// Helper to render a node's content as plain text
static std::string RenderNodeContent(cmark_node *node) {
	char *text = cmark_render_plaintext(node, CMARK_OPT_DEFAULT, 0);
	if (!text)
		return "";
	std::string result(text);
	free(text);
	// Trim trailing newlines
	while (!result.empty() && (result.back() == '\n' || result.back() == '\r')) {
		result.pop_back();
	}
	return result;
}

// The id ParseBlocks derives for a heading, from the heading's markdown text: the
// writer compares an id against it to decide whether the id must be written
// (#120). Parsed, not slugged directly, so markup is rendered first as the
// reader renders it.
std::string HeadingTextSlug(const std::string &heading_markdown) {
	const std::string src = "# " + heading_markdown + "\n";
	cmark_node *doc = cmark_parse_document(src.c_str(), src.size(), CMARK_OPT_DEFAULT);
	const std::unordered_map<std::string, int32_t> no_counts;
	std::string slug;
	cmark_node *heading = doc ? cmark_node_first_child(doc) : nullptr;
	if (heading && cmark_node_get_type(heading) == CMARK_NODE_HEADING) {
		slug = GenerateSectionId(RenderNodeContent(heading), no_counts);
	} else {
		slug = GenerateSectionId(heading_markdown, no_counts);
	}
	if (doc) {
		cmark_node_free(doc);
	}
	return slug;
}

// Maximum inline-nesting depth walked by GetInlineText. Far above any
// legitimate document; guards against unbounded recursion (stack overflow) on
// adversarially deep nesting.
static constexpr int MAX_INLINE_DEPTH = 1000;

// Flatten a node's inline children to a string.
//
// Formatting that carries no information beyond its text -- emphasis, strong,
// code spans, strikethrough -- is dropped, so `**bold**` becomes `bold`. Nodes
// that carry a URL are NOT dropped: a link or an image is written back out in
// markdown form, because the URL cannot be recovered from the text and losing
// it silently is a data loss, not a formatting choice (#21). A cell holding
// `[DuckDB](https://duckdb.org)` therefore still yields
// `[DuckDB](https://duckdb.org)`, byte for byte what v1.5.2 produced from the
// raw source.
//
// Autolinks: cmark represents `<https://x>` as a link whose text equals its
// URL, which is indistinguishable from an explicitly written
// `[https://x](https://x)`. That shape is emitted as `<https://x>` -- lossless
// either way, and the form the source is usually written in.
static std::string GetInlineText(cmark_node *node, int depth = 0) {
	if (depth > MAX_INLINE_DEPTH) {
		throw InvalidInputException("Markdown inline nesting exceeds maximum supported depth (%d)", MAX_INLINE_DEPTH);
	}
	std::string result;
	cmark_node *child = cmark_node_first_child(node);
	while (child) {
		cmark_node_type type = cmark_node_get_type(child);
		if (type == CMARK_NODE_TEXT || type == CMARK_NODE_CODE) {
			const char *literal = cmark_node_get_literal(child);
			if (literal)
				result += literal;
		} else if (type == CMARK_NODE_SOFTBREAK) {
			result += " ";
		} else if (type == CMARK_NODE_LINEBREAK) {
			result += "\n";
		} else if (type == CMARK_NODE_LINK || type == CMARK_NODE_IMAGE) {
			const char *url_c = cmark_node_get_url(child);
			const char *title_c = cmark_node_get_title(child);
			std::string url = url_c ? url_c : "";
			std::string title = title_c ? title_c : "";
			std::string label = GetInlineText(child, depth + 1);
			if (type == CMARK_NODE_LINK && title.empty() && !url.empty() && label == url) {
				result += "<" + url + ">"; // autolink shape
			} else {
				if (type == CMARK_NODE_IMAGE) {
					result += "!";
				}
				result += "[" + label + "](" + url;
				if (!title.empty()) {
					result += " \"" + title + "\"";
				}
				result += ")";
			}
		} else {
			// Emphasis, strong, strikethrough, and anything else whose text is
			// its whole content: recurse and keep only the text.
			result += GetInlineText(child, depth + 1);
		}
		child = cmark_node_next(child);
	}
	return result;
}

// True if `container`'s inline content is a single plain-text run (or empty),
// in which case `text` holds it and no structured decomposition is needed.
// Whether a text run holds a character that would be re-parsed as markup.
//
// cmark DECODES backslash escapes, so `\#` reaches us as a text node holding
// `#` and the escape is unrecoverable from the node alone. The writer can
// re-escape an inline TEXT element, but not a block's `content`: after
// absorption that field holds RENDERED MARKDOWN -- the writer assembles child
// output into it -- so escaping there would destroy the writer's own markup.
//
// So the choice is the READER's. A run with nothing significant in it goes in
// `content`, which is compact and what most prose is. A run carrying a special
// goes to an inline child instead, where the writer will escape it correctly.
// Same information either way; only the representation differs.
static bool NeedsMarkdownEscape(const std::string &text) {
	for (size_t i = 0; i < text.size(); i++) {
		switch (text[i]) {
		case '\\':
		case '`':
		case '*':
		case '[':
		case ']':
			return true;
		case '_':
			if (i == 0 || !std::isalnum(static_cast<unsigned char>(text[i - 1])) || i + 1 >= text.size() ||
			    !std::isalnum(static_cast<unsigned char>(text[i + 1]))) {
				return true;
			}
			break;
		case '<':
			if (i + 1 < text.size() &&
			    (std::isalpha(static_cast<unsigned char>(text[i + 1])) || text[i + 1] == '/' || text[i + 1] == '!')) {
				return true;
			}
			break;
		case '#':
		case '>':
			if (i == 0 || text[i - 1] == '\n') {
				return true;
			}
			break;
		default:
			break;
		}
	}
	return false;
}

// Returns true when the container's text can live in a `content` field rather
// than as an inline child. A run carrying a markdown special CANNOT: `content`
// is not escapable by the writer (after absorption it holds rendered markdown),
// so such a run is reported as NOT simple and routed to a child, where the
// writer escapes it. See NeedsMarkdownEscape.
static bool SingleTextChild(cmark_node *container, std::string &text) {
	cmark_node *c = cmark_node_first_child(container);
	if (!c) {
		text.clear();
		return true;
	}
	if (cmark_node_next(c) != nullptr) {
		return false;
	}
	if (cmark_node_get_type(c) != CMARK_NODE_TEXT) {
		return false;
	}
	const char *lit = cmark_node_get_literal(c);
	text = lit ? lit : "";
	if (NeedsMarkdownEscape(text)) {
		// Not "simple" for our purposes: it must go to an inline child so the
		// writer can escape it. The caller's else-branch already does exactly
		// that, so this needs no new code path.
		text.clear();
		return false;
	}
	return true;
}

// Walk `container`'s inline children, appending kind='inline' MarkdownBlocks
// (bold/italic/code/link/image/text) at `level`. Containers with formatting emit
// an empty-content element then their children at level+1; a leaf with a single
// text run carries that run in `content`.
static void WalkInlines(cmark_node *container, int level, int32_t &order, std::vector<MarkdownBlock> &out,
                        int depth = 0) {
	if (depth > MAX_INLINE_DEPTH) {
		throw InvalidInputException("Markdown inline nesting exceeds maximum supported depth (%d)", MAX_INLINE_DEPTH);
	}
	for (cmark_node *c = cmark_node_first_child(container); c; c = cmark_node_next(c)) {
		cmark_node_type t = cmark_node_get_type(c);
		MarkdownBlock ib;
		ib.kind = "inline";
		ib.level = level;
		ib.encoding = "text";
		ib.block_order = order++;
		const char *lit = cmark_node_get_literal(c);

		switch (t) {
		case CMARK_NODE_TEXT:
			ib.block_type = "text";
			ib.content = lit ? lit : "";
			out.push_back(ib);
			break;
		case CMARK_NODE_CODE:
			ib.block_type = "code";
			ib.content = lit ? lit : "";
			out.push_back(ib);
			break;
		case CMARK_NODE_SOFTBREAK:
			ib.block_type = "text";
			ib.content = " ";
			out.push_back(ib);
			break;
		case CMARK_NODE_LINEBREAK:
			ib.block_type = "linebreak";
			ib.content = "";
			out.push_back(ib);
			break;
		case CMARK_NODE_STRONG:
		case CMARK_NODE_EMPH: {
			ib.block_type = (t == CMARK_NODE_STRONG) ? "bold" : "italic";
			std::string simple;
			if (SingleTextChild(c, simple)) {
				ib.content = simple;
				out.push_back(ib);
			} else {
				ib.content = "";
				out.push_back(ib);
				WalkInlines(c, level + 1, order, out, depth + 1);
			}
			break;
		}
		case CMARK_NODE_LINK:
		case CMARK_NODE_IMAGE: {
			bool is_image = (t == CMARK_NODE_IMAGE);
			ib.block_type = is_image ? "image" : "link";
			const char *url = cmark_node_get_url(c);
			if (url && strlen(url) > 0) {
				ib.attributes[is_image ? "src" : "href"] = url;
			}
			const char *title = cmark_node_get_title(c);
			if (title && strlen(title) > 0) {
				ib.attributes["title"] = title;
			}
			if (is_image) {
				// image label is alt text; keep it in content, no children walked
				ib.content = GetInlineText(c);
				out.push_back(ib);
			} else {
				std::string simple;
				if (SingleTextChild(c, simple)) {
					ib.content = simple;
					out.push_back(ib);
				} else {
					ib.content = "";
					out.push_back(ib);
					WalkInlines(c, level + 1, order, out, depth + 1);
				}
			}
			break;
		}
		case CMARK_NODE_HTML_INLINE: {
			// Raw inline HTML carries its content in the node's LITERAL, not in
			// child text nodes -- so the default arm's GetInlineText() returned
			// EMPTY and the markup was silently dropped:
			//
			//   a <span>b</span> c   ->   a b c
			//   a <br/> c            ->   a  c
			//   a <!-- note --> c    ->   a  c
			//
			// `raw` is the declared inline type for it, and the writer already
			// emits an inline raw's content verbatim, so only the reader was
			// losing it.
			ib.block_type = Vocab::INLINE_RAW;
			const char *lit = cmark_node_get_literal(c);
			ib.content = lit ? lit : "";
			out.push_back(ib);
			break;
		}
		default:
			// Unknown inline node: fall back to its flattened text.
			ib.block_type = "text";
			ib.content = GetInlineText(c);
			out.push_back(ib);
			break;
		}
	}
}

// A list, emitted STRUCTURALLY: list -> list_item -> the item's own blocks.
//
// This replaced a JSON array of item strings, which was not merely a shape the
// vocabulary dislikes -- it DESTROYED content. The old code carried the comment
// "Nested list - skip for now, just get first text", and it meant exactly that:
//
//   - outer            ->   content ["outer", "second"]
//     - inner one           inner one and inner two GONE
//     - inner two
//   - second
//
// and because each item was flattened with GetInlineText, `**bold**` came back
// as bold, `code` lost its backticks, and a second paragraph in an item vanished.
// Every check missed it because every list any of them tested was FLAT and
// one paragraph deep.
//
// Levels descend one at a time, which the conformance rules require: list at L,
// list_item at L+1, the item's paragraph at L+2, that paragraph's inlines at L+3.
// A nested list is just a block child of its item, so it recurses at L+2.
// Matches MAX_INLINE_DEPTH rather than the writer's absorption guard: this file's
// convention is a limit high enough that pathological-but-real input parses, with
// a clear error past it -- 1000 blockquotes and 200 nested emphasis are pinned as
// NOT throwing. A lower limit here would have turned a 500-deep list from a
// silent truncation into a hard error, trading one wrong answer for another.
static constexpr int MAX_LIST_NESTING = 1000;

static void EmitBlockChildren(cmark_node *container, int level, int32_t &order, std::vector<MarkdownBlock> &out,
                              bool structured_inlines, int depth, bool tight_runs = false);

static void EmitListStructural(cmark_node *list_node, int level, int32_t &order, std::vector<MarkdownBlock> &out,
                               bool structured_inlines, int depth = 0) {
	if (depth > MAX_LIST_NESTING) {
		throw InvalidInputException("Markdown list nesting exceeds maximum supported depth (%d)", MAX_LIST_NESTING);
	}

	const bool is_ordered = cmark_node_get_list_type(list_node) == CMARK_ORDERED_LIST;

	MarkdownBlock lb;
	lb.block_type = Vocab::TYPE_LIST;
	lb.level = level;
	lb.encoding = Vocab::ENCODING_TEXT;
	lb.content = "";
	lb.block_order = order++;
	lb.attributes[Vocab::ATTR_LIST_TYPE] = is_ordered ? Vocab::LIST_TYPE_ORDERED : Vocab::LIST_TYPE_BULLET;
	lb.attributes[Vocab::ATTR_ORDERED_LEGACY] = is_ordered ? "true" : "false";
	if (is_ordered) {
		lb.attributes["start"] = std::to_string(cmark_node_get_list_start(list_node));
	}
	out.push_back(lb);

	// TIGHTNESS IS A PROPERTY OF THE LIST, not of an item -- cmark carries it on
	// the list node, beside the list type read above. This reader never asked for
	// it, which is the whole of #60: with no way to distinguish a Plain from a
	// Para, every run was labelled `paragraph` and `- a\n- b` came back identical
	// to `- a\n\n- b`.
	const bool is_tight = cmark_node_get_list_tight(list_node) != 0;

	for (cmark_node *item = cmark_node_first_child(list_node); item; item = cmark_node_next(item)) {
		if (cmark_node_get_type(item) != CMARK_NODE_ITEM) {
			continue;
		}
		MarkdownBlock ib;
		ib.block_type = Vocab::TYPE_LIST_ITEM;
		ib.level = level + 1;
		ib.encoding = Vocab::ENCODING_TEXT;
		ib.content = "";
		ib.block_order = order++;

		// 6.0's content rule: a container with a SINGLE TEXT child holds it in its
		// own content, so `<li>alpha</li>` is list_item(content='alpha') and not
		// list_item > plain('alpha'). It applies only to a TIGHT item -- a Para is a
		// BLOCK child and is never folded, which is the half the blockquote path got
		// wrong by applying this one level too deep.
		//
		// FOLDING ALONE IS NOT SUFFICIENT and that is why `plain` still has to exist
		// as a block: `- a\n  - b` is tight, and its item has TWO children (a run and
		// a sublist), so the container cannot hold the run. A reader that only folded
		// would collapse a nested tight list back onto loose -- the same defect in a
		// narrower case, and worse for looking fixed.
		cmark_node *only = cmark_node_first_child(item);
		const bool lone_para =
		    only && cmark_node_next(only) == nullptr && cmark_node_get_type(only) == CMARK_NODE_PARAGRAPH;
		std::string folded;
		if (is_tight && lone_para && SingleTextChild(only, folded)) {
			ib.content = folded;
			out.push_back(ib);
			continue;
		}

		// A `plain` MUST NOT BE THE ONLY CHILD of a content-empty container. That is
		// upstream's advisory rule, and it is universal -- figure, section, div,
		// blockquote, caption and list_item alike -- "decided by what sits BESIDE the
		// run, never by which element_type is above it".
		//
		// So a tight item whose single run cannot be folded (its inlines are not one
		// text child, e.g. `- **bold** text`) attaches those inlines DIRECTLY to the
		// item. Emitting `plain` here instead would satisfy the block-shape tests and
		// fail the conformance corpus, which is how this was caught: the cmark HTML
		// says what the BLOCKS are and says nothing about where a run with no block
		// sibling belongs.
		//
		// `plain` survives exactly where 6.0 says it is required -- beside block
		// siblings, as in `- a\n  - b`, where the item holds a run AND a sublist.
		if (is_tight && lone_para) {
			out.push_back(ib);
			WalkInlines(only, ib.level + 1, order, out);
			continue;
		}
		out.push_back(ib);

		EmitBlockChildren(item, level + 2, order, out, structured_inlines, depth + 1, is_tight);
	}
}

// A container's BLOCK children, emitted as blocks rather than flattened to text.
//
// The old blockquote path ran GetInlineText over the whole container, which
// concatenated its children with NO separator:
//
//   > quoted para          content: "quoted parasecond para"
//   >
//   > second para          -- words run together across the boundary
//
//   > - one                renders: "> onetwo"
//   > - two                -- the list is destroyed outright
//
// Shared with list items so a list inside a quote and a quote inside a list are
// handled by the same code rather than by two walks that can disagree.
static void EmitBlockChildren(cmark_node *container, int level, int32_t &order, std::vector<MarkdownBlock> &out,
                              bool structured_inlines, int depth, bool tight_runs) {
	if (depth > MAX_LIST_NESTING) {
		throw InvalidInputException("Markdown block nesting exceeds maximum supported depth (%d)", MAX_LIST_NESTING);
	}
	for (cmark_node *c = cmark_node_first_child(container); c; c = cmark_node_next(c)) {
		const cmark_node_type t = cmark_node_get_type(c);
		if (t == CMARK_NODE_LIST) {
			EmitListStructural(c, level, order, out, structured_inlines, depth + 1);
			continue;
		}
		if (t == CMARK_NODE_BLOCK_QUOTE) {
			MarkdownBlock qb;
			qb.block_type = Vocab::TYPE_BLOCKQUOTE;
			qb.level = level;
			qb.encoding = Vocab::ENCODING_TEXT;
			qb.content = "";
			qb.block_order = order++;
			out.push_back(qb);
			// tight_runs deliberately NOT propagated: tightness is a property of the
			// list whose items we are walking, and a blockquote nested in a tight item
			// contains Paras of its own.
			EmitBlockChildren(c, level + 1, order, out, structured_inlines, depth + 1);
			continue;
		}

		MarkdownBlock b;
		b.level = level;
		b.encoding = Vocab::ENCODING_TEXT;
		b.block_order = order++;
		bool walk = false;
		if (t == CMARK_NODE_HEADING) {
			b.block_type = Vocab::TYPE_HEADING;
			b.content = GetInlineText(c);
			b.attributes[Vocab::ATTR_HEADING_LEVEL] = std::to_string(cmark_node_get_heading_level(c));
		} else if (t == CMARK_NODE_CODE_BLOCK) {
			b.block_type = Vocab::TYPE_CODE;
			const char *lit = cmark_node_get_literal(c);
			b.content = lit ? lit : "";
			while (!b.content.empty() && b.content.back() == '\n') {
				b.content.pop_back();
			}
			const char *info = cmark_node_get_fence_info(c);
			if (info && strlen(info) > 0) {
				std::string info_str(info);
				const size_t sp = info_str.find(' ');
				b.attributes["language"] = sp == std::string::npos ? info_str : info_str.substr(0, sp);
			}
		} else if (t == CMARK_NODE_THEMATIC_BREAK) {
			b.block_type = Vocab::TYPE_HR;
			b.content = "";
		} else {
			// Paragraph, and anything else that carries inline content.
			//
			// tight_runs says cmark rendered this item WITHOUT a <p>, so the run is
			// Pandoc's Plain rather than a Para (#60). The distinction is carried by
			// the type, exactly as spec 4.0 added `plain` for -- this reader had been
			// labelling every run `paragraph`, which is how tight and loose lists came
			// back byte-identical. Only the item's DIRECT children are affected: a
			// blockquote or a nested list inside a tight item gets its own answer.
			b.block_type = (tight_runs && t == CMARK_NODE_PARAGRAPH) ? Vocab::TYPE_PLAIN : Vocab::TYPE_PARAGRAPH;
			std::string simple;
			if (structured_inlines && t == CMARK_NODE_PARAGRAPH && !SingleTextChild(c, simple)) {
				b.content = "";
				walk = true;
			} else if (structured_inlines && t == CMARK_NODE_PARAGRAPH) {
				b.content = simple;
			} else {
				b.content = GetInlineText(c);
			}
		}
		out.push_back(b);
		if (walk) {
			WalkInlines(c, b.level + 1, order, out);
		}
	}
}

//===--------------------------------------------------------------------===//
// Pandoc attributes on blocks (#120)
//===--------------------------------------------------------------------===//
//
// duck_blocks_to_md writes the attributes a block's own markdown cannot carry in
// Pandoc's syntax: `# Title {#id .class key="value"}`, "```lang {key="value"}",
// and a fenced div `::: {key="value"}` around a paragraph. cmark knows none of
// it, so without this a round trip read the attributes back as literal text.
//
// Only the TOP-LEVEL blocks of a document are read: headings, code blocks, and
// blocks inside a div. A heading or div nested in a list or quote keeps its
// braces as text.

static bool IsPandocNameChar(char c) {
	return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == ':' || c == '.';
}

// The inside of `{...}`: `#id`, `.class` and `key=value` tokens separated by
// whitespace, a value bare or quoted. Inside quotes a backslash escapes ASCII
// punctuation, as in Pandoc; before any other character it is kept. Returns
// false, and leaves `out` alone, unless EVERY token parses -- `{a}` or `{x y}`
// in prose is not an attribute list.
static bool ParsePandocAttributes(const std::string &s, std::map<std::string, std::string> &out) {
	std::map<std::string, std::string> attrs;
	std::string classes;
	bool any = false;
	size_t i = 0;
	const size_t n = s.size();
	while (true) {
		while (i < n && (s[i] == ' ' || s[i] == '\t')) {
			i++;
		}
		if (i >= n) {
			break;
		}
		if (s[i] == '#' || s[i] == '.') {
			const char sigil = s[i++];
			const size_t start = i;
			while (i < n && IsPandocNameChar(s[i])) {
				i++;
			}
			if (i == start) {
				return false;
			}
			const std::string name = s.substr(start, i - start);
			if (sigil == '#') {
				attrs["id"] = name;
			} else {
				classes += (classes.empty() ? "" : " ") + name;
			}
		} else {
			const size_t start = i;
			while (i < n && IsPandocNameChar(s[i])) {
				i++;
			}
			if (i == start || i >= n || s[i] != '=') {
				return false;
			}
			const std::string key = s.substr(start, i - start);
			i++; // past '='
			std::string value;
			if (i < n && (s[i] == '"' || s[i] == '\'')) {
				const char quote = s[i++];
				bool closed = false;
				while (i < n) {
					const char c = s[i++];
					if (c == '\\' && i < n && std::ispunct(static_cast<unsigned char>(s[i]))) {
						value += s[i++];
						continue;
					}
					if (c == quote) {
						closed = true;
						break;
					}
					value += c;
				}
				if (!closed) {
					return false;
				}
			} else {
				while (i < n && s[i] != ' ' && s[i] != '\t') {
					value += s[i++];
				}
			}
			attrs[key] = value;
		}
		any = true;
		if (i < n && s[i] != ' ' && s[i] != '\t') {
			return false;
		}
	}
	if (!any) {
		return false;
	}
	if (!classes.empty()) {
		attrs["class"] = classes;
	}
	for (auto &kv : attrs) {
		out[kv.first] = kv.second;
	}
	return true;
}

// `text {attrs}` -> `text` and the attributes. The brace must close the text and
// follow whitespace or open it. Tried from the rightmost `{` leftwards, so a `{`
// inside a quoted value does not end the search early -- but only the last
// MAX_ATTRIBUTE_OPENERS of them: each try parses to the end of the line, and an
// unbounded search over a line of many ` {` is quadratic on untrusted input.
static constexpr int MAX_ATTRIBUTE_OPENERS = 8;
static bool SplitTrailingAttributes(const std::string &text, std::string &before,
                                    std::map<std::string, std::string> &attrs) {
	size_t end = text.size();
	while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) {
		end--;
	}
	if (end == 0 || text[end - 1] != '}') {
		return false;
	}
	size_t pos = end - 1;
	// Only a `{` that could open the list counts as a try: the writer escapes a
	// `{` inside a value as `\{`, and those must not use up the tries (#125).
	for (int tries = 0; pos > 0 && tries < MAX_ATTRIBUTE_OPENERS;) {
		pos = text.rfind('{', pos - 1);
		if (pos == std::string::npos) {
			return false;
		}
		if (pos == 0 || text[pos - 1] == ' ' || text[pos - 1] == '\t') {
			tries++;
			std::map<std::string, std::string> parsed;
			if (ParsePandocAttributes(text.substr(pos + 1, end - 1 - pos - 1), parsed)) {
				size_t keep = pos;
				while (keep > 0 && (text[keep - 1] == ' ' || text[keep - 1] == '\t')) {
					keep--;
				}
				before = text.substr(0, keep);
				attrs = parsed;
				return true;
			}
		}
	}
	return false;
}

// Where the reader would take `text`'s trailing `{...}` as attributes: the
// position of its `{`, or npos. The writer escapes that brace (#123).
size_t TrailingAttributesStart(const std::string &text) {
	std::string before;
	std::map<std::string, std::string> attrs;
	if (!SplitTrailingAttributes(text, before, attrs)) {
		return std::string::npos;
	}
	return text.find('{', before.size());
}

// Deeper div openers stay text. Bounds the divs ParseBlocks checks per block.
static constexpr size_t MAX_DIV_NESTING = 32;

// Every block in a div gets a copy of the div's attributes, so the copies grow
// as value size times block count: 310 KB of input asked for 1 GB. ParseBlocks
// refuses a document whose copies pass this total.
static constexpr size_t MAX_DIV_ATTRIBUTE_COPY = 16 * 1024 * 1024;

// CommonMark HTML block types 1-5: the end marker for a line opening one at
// `at`, with `opener` set to the opener's length; "" for any other line. Type 1
// returns "</" and ends at any of its four closing tags.
static std::string HtmlBlockEndMarker(const std::string &line, size_t at, size_t &opener) {
	std::string rest = line.substr(at);
	std::transform(rest.begin(), rest.end(), rest.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	for (const char *tag : {"<script", "<pre", "<style", "<textarea"}) {
		const size_t n = strlen(tag);
		if (rest.compare(0, n, tag) == 0 &&
		    (rest.size() == n || rest[n] == ' ' || rest[n] == '\t' || rest[n] == '>' || rest[n] == '\r')) {
			opener = n;
			return "</";
		}
	}
	if (rest.compare(0, 4, "<!--") == 0) {
		opener = 4;
		return "-->";
	}
	if (rest.compare(0, 9, "<![cdata[") == 0) {
		opener = 9;
		return "]]>";
	}
	if (rest.compare(0, 2, "<?") == 0) {
		opener = 2;
		return "?>";
	}
	if (rest.size() > 2 && rest[1] == '!' && std::isalpha(static_cast<unsigned char>(rest[2]))) {
		opener = 2;
		return ">";
	}
	return "";
}

// Does `line` open a CommonMark type 6 HTML block (a block-level tag name, as
// in CommonMark 0.29) at `at`? Only type 6, not type 7, can interrupt a
// paragraph (#124).
static bool OpensHtmlBlockType6(const std::string &line, size_t at) {
	static const std::set<std::string> TAGS {
	    "address",  "article",    "aside",  "base",    "basefont", "blockquote", "body",     "caption",  "center",
	    "col",      "colgroup",   "dd",     "details", "dialog",   "dir",        "div",      "dl",       "dt",
	    "fieldset", "figcaption", "figure", "footer",  "form",     "frame",      "frameset", "h1",       "h2",
	    "h3",       "h4",         "h5",     "h6",      "head",     "header",     "hr",       "html",     "iframe",
	    "legend",   "li",         "link",   "main",    "menu",     "menuitem",   "nav",      "noframes", "ol",
	    "optgroup", "option",     "p",      "param",   "section",  "source",     "summary",  "table",    "tbody",
	    "td",       "tfoot",      "th",     "thead",   "title",    "tr",         "track",    "ul"};
	size_t i = at + 1;
	if (i < line.size() && line[i] == '/') {
		i++;
	}
	std::string name;
	while (i < line.size() && std::isalnum(static_cast<unsigned char>(line[i]))) {
		name += static_cast<char>(std::tolower(static_cast<unsigned char>(line[i++])));
	}
	const bool ends = i == line.size() || line[i] == ' ' || line[i] == '\t' || line[i] == '>' || line[i] == '\r' ||
	                  line.compare(i, 2, "/>") == 0;
	return ends && TAGS.count(name) > 0;
}

// Does `line`, from `from`, hold the end marker of an HTML block of types 1-5?
static bool HtmlBlockEnds(const std::string &line, size_t from, const std::string &marker) {
	if (from >= line.size()) {
		return false;
	}
	std::string rest = line.substr(from);
	if (marker != "</") {
		return rest.find(marker) != std::string::npos;
	}
	std::transform(rest.begin(), rest.end(), rest.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	for (const char *close : {"</script>", "</pre>", "</style>", "</textarea>"}) {
		if (rest.find(close) != std::string::npos) {
			return true;
		}
	}
	return false;
}

struct DivRange {
	int open_line;
	int close_line;
	std::map<std::string, std::string> attrs;
};

struct LineAttributes {
	std::map<int, std::map<std::string, std::string>> blocks; // heading or code-fence line -> attributes
	std::vector<DivRange> divs;                               // ordered by open_line
};

// Takes the attribute syntax that cmark would read as text out of the source,
// before cmark sees it, and records it by line. Every line keeps its place, so
// cmark's start lines still index into what is recorded: a div fence becomes an
// empty line, and a heading loses only its trailing `{...}`.
//
// Lines inside a fenced code block or an HTML block are left alone, and only a
// line at column 0 is read: an indented one can belong to a list item, whose
// blocks this does not reach, and its braces would be lost rather than read.
static std::string ExtractLineAttributes(const std::string &body, LineAttributes &found) {
	// A line ends at LF, CR or CRLF, as cmark ends one, so the line numbers here
	// are cmark's start lines. Each line keeps its ending for the output.
	std::vector<std::string> lines;
	std::vector<std::string> endings;
	{
		size_t start = 0;
		while (true) {
			const size_t eol = body.find_first_of("\r\n", start);
			if (eol == std::string::npos) {
				lines.push_back(body.substr(start));
				endings.emplace_back();
				break;
			}
			const size_t len = body.compare(eol, 2, "\r\n") == 0 ? 2 : 1;
			lines.push_back(body.substr(start, eol - start));
			endings.push_back(body.substr(eol, len));
			start = eol + len;
		}
	}
	auto is_blank = [](const std::string &l) {
		return l.find_first_not_of(" \t\r") == std::string::npos;
	};
	// A line of 3+ colons; `rest` is what follows them, trimmed.
	auto colon_fence = [](const std::string &l, std::string &rest) {
		size_t i = 0;
		while (i < l.size() && l[i] == ':') {
			i++;
		}
		if (i < 3) {
			return false;
		}
		rest = l.substr(i);
		const size_t first = rest.find_first_not_of(" \t\r");
		const size_t last = rest.find_last_not_of(" \t\r");
		rest = first == std::string::npos ? "" : rest.substr(first, last - first + 1);
		return true;
	};
	// A line made only of `c` (at least `min` of them) and spaces.
	auto only_marker = [](const std::string &l, size_t from, char c, size_t min) {
		size_t n = 0;
		for (size_t i = from; i < l.size(); i++) {
			if (l[i] == c) {
				n++;
			} else if (l[i] != ' ' && l[i] != '\t' && l[i] != '\r') {
				return false;
			}
		}
		return n >= min;
	};
	// A list item or block quote line, or a table's delimiter row: it opens a
	// container, and a paragraph inside one is not top-level text.
	auto opens_container = [](const std::string &l, size_t indent, size_t cols) {
		if (cols >= 4 || indent >= l.size()) {
			return false;
		}
		auto marker_end = [&](size_t i) {
			return i == l.size() || l[i] == ' ' || l[i] == '\t' || l[i] == '\r';
		};
		const char c = l[indent];
		if (c == '>' || ((c == '-' || c == '*' || c == '+') && marker_end(indent + 1))) {
			return true;
		}
		size_t d = indent;
		while (d < l.size() && d - indent < 9 && l[d] >= '0' && l[d] <= '9') {
			d++;
		}
		if (d > indent && d < l.size() && (l[d] == '.' || l[d] == ')') && marker_end(d + 1)) {
			return true;
		}
		return l.find('|') != std::string::npos && l.find('-') != std::string::npos &&
		       l.find_first_not_of("|:- \t\r") == std::string::npos;
	};

	std::vector<bool> blank_out(lines.size(), false);
	std::vector<std::pair<int, std::map<std::string, std::string>>> open_divs;
	char fence_char = 0;
	size_t fence_len = 0;
	bool in_html = false;
	std::string html_end;      // types 1-5: the end marker ("" = ends at a blank line)
	size_t skipped_divs = 0;   // openers over MAX_DIV_NESTING, still to be closed
	bool in_para = false;      // the line before was top-level paragraph text, as far as this pass knows
	bool in_container = false; // a list, block quote or table may still be open
	for (size_t idx = 0; idx < lines.size(); idx++) {
		std::string &line = lines[idx];
		const int line_no = static_cast<int>(idx) + 1;
		const bool prev_para = in_para;
		in_para = false;
		// `indent` counts the characters of leading space or tab, `cols` the columns
		// they span: a tab runs to the next multiple of 4, so one tab is already
		// indented code (#128).
		size_t indent = 0;
		size_t cols = 0;
		while (indent < line.size() && cols < 4 && (line[indent] == ' ' || line[indent] == '\t')) {
			cols += line[indent] == ' ' ? 1 : 4 - cols % 4;
			indent++;
		}
		// Code fences, as CommonMark opens and closes them.
		if (cols < 4 && indent < line.size() && (line[indent] == '`' || line[indent] == '~') && !in_html) {
			const char c = line[indent];
			size_t run = 0;
			while (indent + run < line.size() && line[indent + run] == c) {
				run++;
			}
			if (run >= 3) {
				const std::string after = line.substr(indent + run);
				if (fence_char == 0) {
					if (c != '`' || after.find('`') == std::string::npos) {
						fence_char = c;
						fence_len = run;
						// "```lang {attrs}": the info string keeps the language.
						std::string before;
						std::map<std::string, std::string> attrs;
						if (indent == 0 && SplitTrailingAttributes(after, before, attrs)) {
							line = line.substr(0, indent + run) + before;
							found.blocks[line_no] = attrs;
						}
						continue;
					}
				} else if (c == fence_char && run >= fence_len && is_blank(after)) {
					fence_char = 0;
					continue;
				}
			}
		}
		if (fence_char != 0) {
			continue;
		}
		// An HTML block is raw, so nothing in it is read. Types 1-5 (<script>,
		// <pre>, <style>, <textarea>; <!--; <?; <!X; <![CDATA[) run to their end
		// marker, which may be on the opening line; types 6 and 7 run to the next
		// blank line. Any other line that opens with `<` is taken as 6 or 7, which
		// at worst leaves a paragraph's attribute syntax as text.
		if (in_html) {
			in_html = html_end.empty() ? !is_blank(line) : !HtmlBlockEnds(line, 0, html_end);
			continue;
		}
		// The end marker is looked for from the line's start, as cmark does, so
		// `<!-->` opens and closes a comment. A type 7 line cannot interrupt a
		// paragraph, so after paragraph text it is text (#124).
		if (cols < 4 && indent < line.size() && line[indent] == '<') {
			size_t opener = 0;
			const std::string end = HtmlBlockEndMarker(line, indent, opener);
			if (!end.empty() || !prev_para || OpensHtmlBlockType6(line, indent)) {
				html_end = end;
				in_html = html_end.empty() || !HtmlBlockEnds(line, indent, html_end);
				continue;
			}
		}
		// ATX heading with trailing attributes.
		if (indent == 0 && !line.empty() && line[0] == '#') {
			size_t hashes = 0;
			while (hashes < line.size() && line[hashes] == '#') {
				hashes++;
			}
			if (hashes <= 6 && hashes < line.size() && (line[hashes] == ' ' || line[hashes] == '\t')) {
				std::string before;
				std::map<std::string, std::string> attrs;
				if (SplitTrailingAttributes(line.substr(hashes), before, attrs)) {
					line = line.substr(0, hashes) + before;
					found.blocks[line_no] = attrs;
				}
			}
			continue;
		}
		// Fenced div. It opens only after a blank line (or another fence), as a
		// paragraph would otherwise swallow the line.
		std::string rest;
		if (indent == 0 && colon_fence(line, rest)) {
			if (rest.empty()) {
				if (skipped_divs > 0) {
					skipped_divs--; // closes an opener over the cap, which stayed text
				} else if (!open_divs.empty()) {
					found.divs.push_back({open_divs.back().first, line_no, open_divs.back().second});
					blank_out[open_divs.back().first - 1] = true;
					blank_out[idx] = true;
					open_divs.pop_back();
				}
			} else if (rest.size() >= 2 && rest.front() == '{' && rest.back() == '}') {
				const bool after_break = idx == 0 || is_blank(lines[idx - 1]) || blank_out[idx - 1] ||
				                         (!open_divs.empty() && open_divs.back().first == line_no - 1);
				std::map<std::string, std::string> attrs;
				if (after_break && ParsePandocAttributes(rest.substr(1, rest.size() - 2), attrs)) {
					if (open_divs.size() < MAX_DIV_NESTING && skipped_divs == 0) {
						open_divs.emplace_back(line_no, attrs);
					} else {
						skipped_divs++;
					}
				}
			}
		}
		// cmark opens a type 7 block after any line that is not top-level paragraph
		// text (blocks.c: `cont_type != CMARK_NODE_PARAGRAPH`). So in_para is set
		// only when the line is sure to be one; when unsure, the next `<` line is
		// taken as HTML, which at worst leaves attribute syntax as text. A div
		// fence line is removed before cmark sees it, so it is not text either.
		const bool after_blank = idx == 0 || is_blank(lines[idx - 1]) || blank_out[idx - 1];
		if (opens_container(line, indent, cols)) {
			in_container = true;
		} else if (indent == 0 && after_blank && !is_blank(line)) {
			in_container = false;
		}
		// An ATX heading indented 1 to 3 columns is a heading, not paragraph text.
		bool indented_atx = false;
		if (indent > 0 && cols < 4 && indent < line.size() && line[indent] == '#') {
			size_t h = indent;
			while (h < line.size() && line[h] == '#') {
				h++;
			}
			indented_atx =
			    h - indent <= 6 && (h == line.size() || line[h] == ' ' || line[h] == '\t' || line[h] == '\r');
		}
		const bool not_text = in_container || indented_atx || (cols >= 4 && !prev_para) ||
		                      only_marker(line, indent, '*', 3) || only_marker(line, indent, '_', 3) ||
		                      only_marker(line, indent, '-', 1) || only_marker(line, indent, '=', 1);
		in_para =
		    !not_text && !blank_out[idx] && !is_blank(line) && (open_divs.empty() || open_divs.back().first != line_no);
	}
	std::sort(found.divs.begin(), found.divs.end(),
	          [](const DivRange &a, const DivRange &b) { return a.open_line < b.open_line; });

	std::string out;
	out.reserve(body.size());
	for (size_t idx = 0; idx < lines.size(); idx++) {
		const bool emits_text = !blank_out[idx] && !lines[idx].empty();
		// A removed line leaves an empty one, so a CR ending can now sit before an
		// LF ending, and cmark reads `\r\n` as one line end: it counts one line
		// fewer, and every later attribute lands one block early. That holds for a
		// RUN of CR endings too: with two or more emptied or empty lines in a row,
		// only the last CR joins the LF if it is the only one rewritten, and the
		// one before it joins the new LF in its turn. LF ends a line as CR does,
		// so every CR ending written right before an LF ending, with no text
		// between, is written as LF. A document with no removed line is unchanged:
		// there a CR before an LF was already one CRLF ending.
		if (!emits_text && !endings[idx].empty() && endings[idx][0] == '\n') {
			for (size_t back = out.size(); back > 0 && out[back - 1] == '\r'; back--) {
				out[back - 1] = '\n';
			}
		}
		if (emits_text) {
			out += lines[idx];
		}
		out += endings[idx];
	}
	return out;
}

std::vector<MarkdownBlock> ParseBlocks(const std::string &markdown_str, bool structured_inlines) {
	std::vector<MarkdownBlock> blocks;

	if (markdown_str.empty()) {
		return blocks;
	}

	// 0, not 1. The recovery contract is normative: "element_order is dense from
	// 0 over the list a reader EMITS, synthetic markers included" (see
	// duck_block_vocabulary.hpp) and docs/doc_block_spec.md calls the column
	// 0-indexed. This initializer is the only origin -- every ++ below and the
	// counters threaded into EmitBlockChildren and EmitListStructural derive from
	// it -- so it was the whole of the bug (#59).
	//
	// No validator could have caught this and none ever will: Block Validation
	// rule 3 says "element_order is non-negative integer", which 1 satisfies.
	// "Dense from 0" is a property of the LIST, and every validation predicate in
	// the spec is about a single duck_block. webbed and panduck's native readers
	// already emitted 0, so this reader was the outlier.
	int32_t block_order = 0;

	// Check for frontmatter first. The MATCH is used rather than the extracted
	// string because the fence determines the encoding: `---` is YAML, `+++` is
	// TOML. Reporting TOML as 'yaml' would be a worse failure than the flattening
	// this replaced -- it would hand a consumer bytes that parse cleanly as the
	// wrong format rather than failing loudly.
	auto fm_match = FindFrontmatter(markdown_str);
	std::string frontmatter = fm_match.found ? markdown_str.substr(fm_match.body_start, fm_match.body_len) : "";
	if (!frontmatter.empty()) {
		// LEVEL 1, ruled by duck_block_utils at 2771e9e (they coordinate the spec;
		// Teague routed the question there). `level` is depth, and 1 means NOT
		// NESTED -- it is not a claim of depth inside something. A frontmatter blob
		// sits at the top level of its document exactly as the first paragraph
		// does, so 1 is what it shares with every other top-level element. There is
		// nothing shallower than the top, so 0 has no referent, and the validator
		// rejects it.
		//
		// This was held open as a breaking change to documented public API. That
		// turned out to be wrong, and it is worth recording why so it is not
		// re-litigated. MEASURED 2026-09-01, all three supposed dependents:
		//
		//   read_markdown_sections   level 0-6 is heading RANK, a DIFFERENT column
		//                            on a different function -- unaffected, still 0
		//   COPY document mode       "level = 0 as frontmatter" is that mode's own
		//                            convention over (level, title, content)
		//   duck_block writer        keys on element_type, not level: `metadata`
		//                            renders as frontmatter at 0 and at 1 alike
		//
		// So nothing documented reads this column's 0. The block reader's `level`
		// was ALREADY pure depth -- every top-level element carries 1 and heading
		// rank lives in attributes['heading_level'] -- and frontmatter was the one
		// row that disagreed with its own column.
		MarkdownBlock fm_block;
		// `metadata` + role='frontmatter', declared in spec 6.2. `frontmatter` was
		// never a vocabulary type -- one type plus a role attribute is the spec's
		// own stated principle, "rather than minting a type per variant", and it
		// keeps what the old name carried: the TYPE says which of the two metadata
		// homes this is (a verbatim blob, not the kind='value' tree), the ROLE says
		// which source construct it came from.
		fm_block.block_type = Vocab::TYPE_METADATA;
		fm_block.attributes[Vocab::ATTR_ROLE] = Vocab::ROLE_FRONTMATTER;
		fm_block.content = frontmatter;
		fm_block.level = 1;
		fm_block.encoding = fm_match.delimiter == '+' ? Vocab::ENCODING_TOML : Vocab::ENCODING_YAML;
		// EMITTED FIRST, because that is where it WAS. Metadata keeps its source
		// position (ruled 2026-09-02, 203b484):
		//
		//   positioned at the top     -> first, role='frontmatter'   <- this reader
		//   positioned at the bottom  -> last,  role='tailmatter'
		//   no position in the source -> last,  role='document'
		//
		// Tailmatter is the FALLBACK, not the convention: it is where metadata goes
		// when the source gave it none -- pandoc's `meta`, an EPUB's OPF, a docx
		// core.xml, which are properties OF a file rather than blocks IN it. A
		// reader that matched a literal `---` at byte 0 knows exactly where the
		// block was and says so. Front matter is called front matter because of
		// where it is.
		//
		// The cost is real and was accepted rather than hidden: a document gaining
		// frontmatter shifts every body element_order, so a structural diff reports
		// the body as moved. Appending everything would avoid that, and it is not
		// worth discarding the source's own structure to make a diff tidier.
		fm_block.block_order = block_order++;
		blocks.push_back(fm_block);
	}

	// Strip frontmatter before parsing with cmark
	// #120: Pandoc attribute syntax comes out of the source before cmark sees it.
	LineAttributes line_attrs;
	std::string body = ExtractLineAttributes(StripFrontmatter(markdown_str), line_attrs);
	// Top-level blocks come in line order, so one sweep over the divs (sorted by
	// open line) keeps the ones open at each block; nesting bounds how many.
	size_t next_div = 0;
	std::vector<const DivRange *> open_divs;
	size_t div_copy_bytes = 0;

	// Parse with cmark-gfm (with extensions for tables)
	EnsureCmarkExtensionsRegistered();
	cmark_parser *parser = cmark_parser_new(CMARK_OPT_DEFAULT);

	// Enable GFM extensions
	cmark_syntax_extension *table_ext = cmark_find_syntax_extension("table");
	if (table_ext) {
		cmark_parser_attach_syntax_extension(parser, table_ext);
	}

	cmark_parser_feed(parser, body.c_str(), body.length());
	cmark_node *doc = cmark_parser_finish(parser);
	cmark_parser_free(parser);

	if (!doc) {
		return blocks;
	}

	// Iterate through top-level children of the document
	cmark_node *child = cmark_node_first_child(doc);

	while (child) {
		cmark_node_type node_type = cmark_node_get_type(child);
		MarkdownBlock block;
		const size_t first_emitted = blocks.size(); // #120: a direct emitter's container lands here
		block.encoding = "text";
		block.level = 1; // Document-level blocks have level=1
		block.block_order = block_order++;
		bool emit_inlines = false;            // structured inline children follow this block
		bool emitted_directly = false;        // the case pushed its own elements (lists)
		cmark_node *inline_container = child; // node whose inline children to walk

		switch (node_type) {
		case CMARK_NODE_HEADING: {
			block.block_type = "heading";
			int heading_level = cmark_node_get_heading_level(child);
			// A heading carries BOTH, and it is the one element where both are
			// meaningful. `content` stays the flattened title, because that is what
			// a title IS for -- md_extract_sections, read_markdown_sections and the
			// section_id slug all want a string, and every existing consumer reads
			// this field. The inline CHILDREN carry the formatting.
			//
			// Until 2026-09-01 only the flattened form existed, so `# **Bold** t`
			// and `# Bold t` produced byte-identical output and a round trip
			// rewrote the first as the second. A distinction the source makes,
			// removed silently and irreversibly -- which the duck_block ruling on
			// pandoc fidelity leaves forbidden even where enhancement is allowed.
			// This repo's own README lost the backticks off four API headings.
			block.content = GetInlineText(child);
			std::string heading_simple;
			if (structured_inlines && !SingleTextChild(child, heading_simple)) {
				emit_inlines = true;
				inline_container = child;
			}

			// Store heading level as attribute (H1=1, H2=2, etc.)
			block.attributes["heading_level"] = std::to_string(heading_level);

			// Generate ID from the heading's rendered text, as read_markdown_sections does
			// and as pandoc does (#111). block.content keeps the source's markup, so
			// '[HTML](x)' there would put the URL into the id.
			std::unordered_map<std::string, int32_t> id_counts;
			block.attributes["id"] = GenerateSectionId(RenderNodeContent(child), id_counts);
			break;
		}

		case CMARK_NODE_PARAGRAPH: {
			block.block_type = "paragraph";
			std::string simple;
			if (structured_inlines && !SingleTextChild(child, simple)) {
				block.content = ""; // rich text carried by inline children
				emit_inlines = true;
			} else if (structured_inlines) {
				block.content = simple; // single plain-text run
			} else {
				// Legacy path: render inline formatting back to markdown text.
				char *md = cmark_render_commonmark(child, CMARK_OPT_DEFAULT, 0);
				if (md) {
					block.content = md;
					free(md);
					// Trim trailing newlines
					while (!block.content.empty() && (block.content.back() == '\n' || block.content.back() == '\r')) {
						block.content.pop_back();
					}
				}
			}
			break;
		}

		case CMARK_NODE_CODE_BLOCK: {
			block.block_type = "code";
			const char *literal = cmark_node_get_literal(child);
			block.content = literal ? literal : "";
			// Trim trailing newline from code content
			while (!block.content.empty() && block.content.back() == '\n') {
				block.content.pop_back();
			}
			const char *info = cmark_node_get_fence_info(child);
			if (info && strlen(info) > 0) {
				// Parse language from info string (first word)
				std::string info_str(info);
				size_t space_pos = info_str.find(' ');
				if (space_pos != std::string::npos) {
					block.attributes["language"] = info_str.substr(0, space_pos);
					block.attributes["info_string"] = info_str;
				} else {
					block.attributes["language"] = info_str;
				}
			}
			break;
		}

		case CMARK_NODE_BLOCK_QUOTE: {
			block.block_type = "blockquote";
			block.level = 1; // Could calculate nesting depth
			// A SINGLE-PARAGRAPH BLOCKQUOTE USED TO FOLD ITS PARAGRAPH AWAY (#60).
			// `> quoted` became blockquote(content='quoted') with no child, so
			// BlockQuote[Para[Str]] and BlockQuote[Plain[Str]] were indistinguishable
			// and the export was Plain. cmark's own answer is
			// <blockquote><p>quoted</p></blockquote> -- there IS a paragraph.
			//
			// The fold was 6.0's content rule applied one level too deep: it called
			// SingleTextChild on the PARAGRAPH and then wrote onto the BLOCKQUOTE,
			// skipping the paragraph node. The rule says a single TEXT child, and a
			// Para is a BLOCK child. Every blockquote now takes the block path, which
			// was already correct for every other shape.
			if (structured_inlines) {
				// Emit the children as BLOCKS. Flattening with GetInlineText
				// concatenated them with no separator ("quoted para" + "second para"
				// came back as "quoted parasecond para") and destroyed a nested list
				// outright.
				block.content = "";
				block_order = block.block_order;
				MarkdownBlock qb;
				qb.block_type = Vocab::TYPE_BLOCKQUOTE;
				qb.level = block.level;
				qb.encoding = Vocab::ENCODING_TEXT;
				qb.content = "";
				qb.block_order = block_order++;
				blocks.push_back(qb);
				EmitBlockChildren(child, qb.level + 1, block_order, blocks, structured_inlines, 0);
				emitted_directly = true;
			} else {
				// Legacy path: render blockquote content back to markdown, strip '>'.
				char *md = cmark_render_commonmark(child, CMARK_OPT_DEFAULT, 0);
				if (md) {
					block.content = md;
					free(md);
					// Remove leading > and trim
					std::string result;
					std::istringstream iss(block.content);
					std::string line;
					while (std::getline(iss, line)) {
						// Remove leading "> " or ">"
						if (line.length() >= 2 && line[0] == '>' && line[1] == ' ') {
							result += line.substr(2) + "\n";
						} else if (line.length() >= 1 && line[0] == '>') {
							result += line.substr(1) + "\n";
						} else {
							result += line + "\n";
						}
					}
					// Trim trailing newlines
					while (!result.empty() && result.back() == '\n') {
						result.pop_back();
					}
					block.content = result;
				}
			}
			break;
		}

		case CMARK_NODE_LIST: {
			// Rewind the order this iteration pre-allocated: the emitter numbers
			// every element it produces, starting with the list itself.
			block_order = block.block_order;
			EmitListStructural(child, block.level, block_order, blocks, structured_inlines);
			emitted_directly = true;
			break;
		}

		case CMARK_NODE_THEMATIC_BREAK: {
			block.block_type = "hr";
			block.content = "";
			break;
		}

		case CMARK_NODE_HTML_BLOCK: {
			block.block_type = "html";
			const char *literal = cmark_node_get_literal(child);
			block.content = literal ? literal : "";
			// Trim trailing newlines
			while (!block.content.empty() && block.content.back() == '\n') {
				block.content.pop_back();
			}
			break;
		}

		default: {
			// Handle table extension and other nodes
			const char *type_string = cmark_node_get_type_string(child);
			if (type_string && strcmp(type_string, "table") == 0) {
				block.block_type = "table";
				block.encoding = "json";

				// Build JSON representation of table
				std::string headers_json = "";
				std::string rows_json = "";
				bool is_first_row = true;
				bool first_data_row = true;

				// Get table rows - in GFM tables, first row is always the header
				// The table may have table_header and table_row children
				cmark_node *row = cmark_node_first_child(child);

				while (row) {
					const char *row_type = cmark_node_get_type_string(row);
					// Accept both table_row and table_header node types
					bool is_row_node =
					    row_type && (strcmp(row_type, "table_row") == 0 || strcmp(row_type, "table_header") == 0);
					if (is_row_node) {
						std::string row_json = "[";
						bool first_cell = true;

						cmark_node *cell = cmark_node_first_child(row);
						while (cell) {
							const char *cell_type = cmark_node_get_type_string(cell);
							// Accept table_cell and any header cell variants
							bool is_cell = cell_type && (strcmp(cell_type, "table_cell") == 0 ||
							                             strstr(cell_type, "cell") != nullptr);
							if (is_cell) {
								if (!first_cell)
									row_json += ", ";
								first_cell = false;

								std::string cell_text = GetInlineText(cell);
								row_json += "\"" + EscapeJSONString(cell_text) + "\"";
							}
							cell = cmark_node_next(cell);
						}
						row_json += "]";

						// First row is always the header in GFM tables
						if (is_first_row) {
							headers_json = row_json;
							is_first_row = false;
						} else {
							if (!first_data_row)
								rows_json += ", ";
							first_data_row = false;
							rows_json += row_json;
						}
					}
					row = cmark_node_next(row);
				}

				std::string json = "{\"headers\": " + headers_json + ", \"rows\": [" + rows_json + "]}";
				block.content = json;
			} else {
				// Unknown block type - render as raw
				block.block_type = "raw";
				char *md = cmark_render_commonmark(child, CMARK_OPT_DEFAULT, 0);
				if (md) {
					block.content = md;
					free(md);
				}
				if (type_string) {
					block.attributes["original_type"] = type_string;
				}
			}
			break;
		}
		}

		// #120: attributes ExtractLineAttributes took out, by the block's first
		// line. Applied last, so an explicit `#id` replaces the derived slug.
		// Outer divs first, so an inner div's value wins. A list or quote emits
		// itself, so its div attributes go on the container it pushed first:
		// the fences are already gone from the source, and skipping it would
		// lose them.
		const int start_line = cmark_node_get_start_line(child);
		MarkdownBlock *target = &block;
		if (emitted_directly) {
			target = first_emitted < blocks.size() ? &blocks[first_emitted] : nullptr;
		}
		while (next_div < line_attrs.divs.size() && line_attrs.divs[next_div].open_line < start_line) {
			open_divs.push_back(&line_attrs.divs[next_div++]);
		}
		open_divs.erase(std::remove_if(open_divs.begin(), open_divs.end(),
		                               [start_line](const DivRange *d) { return d->close_line <= start_line; }),
		                open_divs.end());
		for (const DivRange *div : open_divs) {
			if (target) {
				for (const auto &kv : div->attrs) {
					div_copy_bytes += kv.first.size() + kv.second.size();
					if (div_copy_bytes > MAX_DIV_ATTRIBUTE_COPY) {
						cmark_node_free(doc);
						throw DivAttributeCapExceeded {static_cast<unsigned long long>(MAX_DIV_ATTRIBUTE_COPY)};
					}
					target->attributes[kv.first] = kv.second;
				}
			}
		}
		if (emitted_directly) {
			child = cmark_node_next(child);
			continue;
		}
		if (node_type == CMARK_NODE_HEADING || node_type == CMARK_NODE_CODE_BLOCK) {
			auto own = line_attrs.blocks.find(start_line);
			if (own != line_attrs.blocks.end()) {
				for (const auto &kv : own->second) {
					block.attributes[kv.first] = kv.second;
				}
			}
		}
		blocks.push_back(block);
		if (emit_inlines) {
			WalkInlines(inline_container, block.level + 1, block_order, blocks);
		}
		child = cmark_node_next(child);
	}

	cmark_node_free(doc);
	return blocks;
}

std::vector<MarkdownLink> ExtractLinks(const std::string &markdown_str_in) {
	std::vector<MarkdownLink> links;

	if (markdown_str_in.empty()) {
		return links;
	}
	// #58: frontmatter is document metadata, not body content. KeepLines pads the
	// removed region with newlines so line_number still points at the original
	// document rather than at the body's own numbering.
	const std::string markdown_str = StripFrontmatterKeepLines(markdown_str_in);

	// Pre-scan for reference link definitions to detect reference-style links.
	// Reference definitions look like: [id]: url "optional title".
	// Linear per-line parser replacing R"(^\s*\[([^\]]+)\]:\s+<?([^\s>]+)>?)"
	// (a single unterminated "[" line could otherwise overflow the stack).
	std::set<std::string> reference_urls;
	std::istringstream stream(markdown_str);
	std::string line;
	while (std::getline(stream, line)) {
		std::string url;
		size_t i = 0;
		size_t n = line.size();
		// ^\s*
		while (i < n && std::isspace(static_cast<unsigned char>(line[i]))) {
			i++;
		}
		if (i >= n || line[i] != '[') {
			continue;
		}
		i++; // past '['
		size_t label_start = i;
		while (i < n && line[i] != ']') {
			i++;
		}
		if (i >= n || i == label_start) { // no closing ']' or empty label
			continue;
		}
		i++; // past ']'
		if (i >= n || line[i] != ':') {
			continue;
		}
		i++; // past ':'
		// \s+
		size_t ws_start = i;
		while (i < n && std::isspace(static_cast<unsigned char>(line[i]))) {
			i++;
		}
		if (i == ws_start) { // need at least one whitespace
			continue;
		}
		// optional '<'
		if (i < n && line[i] == '<') {
			i++;
		}
		// ([^\s>]+)
		size_t url_start = i;
		while (i < n && !std::isspace(static_cast<unsigned char>(line[i])) && line[i] != '>') {
			i++;
		}
		if (i == url_start) { // empty URL
			continue;
		}
		url = line.substr(url_start, i - url_start);
		reference_urls.insert(url);
	}

	// Parse with cmark-gfm
	cmark_parser *parser = cmark_parser_new(CMARK_OPT_DEFAULT);
	cmark_parser_feed(parser, markdown_str.c_str(), markdown_str.length());
	cmark_node *doc = cmark_parser_finish(parser);

	// Walk the AST looking for link nodes
	cmark_iter *iter = cmark_iter_new(doc);
	cmark_event_type ev_type;

	while ((ev_type = cmark_iter_next(iter)) != CMARK_EVENT_DONE) {
		cmark_node *cur = cmark_iter_get_node(iter);

		if (ev_type == CMARK_EVENT_ENTER && cmark_node_get_type(cur) == CMARK_NODE_LINK) {
			MarkdownLink link;

			// Get link properties
			const char *url = cmark_node_get_url(cur);
			const char *title = cmark_node_get_title(cur);

			link.url = url ? url : "";
			link.title = title ? title : "";
			link.line_number = cmark_node_get_start_line(cur);

			// Check if this URL matches a reference definition
			link.is_reference = reference_urls.find(link.url) != reference_urls.end();

			// Get link text from child text nodes
			cmark_node *child = cmark_node_first_child(cur);
			std::string text;
			while (child) {
				if (cmark_node_get_type(child) == CMARK_NODE_TEXT) {
					const char *child_text = cmark_node_get_literal(child);
					if (child_text)
						text += child_text;
				} else if (cmark_node_get_type(child) == CMARK_NODE_CODE) {
					// Handle inline code within links
					const char *code_text = cmark_node_get_literal(child);
					if (code_text)
						text += code_text;
				}
				child = cmark_node_next(child);
			}
			link.text = text;

			links.push_back(link);
		}
	}

	// Cleanup
	cmark_iter_free(iter);
	cmark_node_free(doc);
	cmark_parser_free(parser);

	return links;
}

std::vector<MarkdownImage> ExtractImages(const std::string &markdown_str_in) {
	std::vector<MarkdownImage> images;

	if (markdown_str_in.empty()) {
		return images;
	}
	// #58: frontmatter is document metadata, not body content. KeepLines pads the
	// removed region with newlines so line_number still points at the original
	// document rather than at the body's own numbering.
	const std::string markdown_str = StripFrontmatterKeepLines(markdown_str_in);

	// Parse with cmark-gfm
	cmark_parser *parser = cmark_parser_new(CMARK_OPT_DEFAULT);
	cmark_parser_feed(parser, markdown_str.c_str(), markdown_str.length());
	cmark_node *doc = cmark_parser_finish(parser);

	// Walk the AST looking for image nodes
	cmark_iter *iter = cmark_iter_new(doc);
	cmark_event_type ev_type;

	while ((ev_type = cmark_iter_next(iter)) != CMARK_EVENT_DONE) {
		cmark_node *cur = cmark_iter_get_node(iter);

		if (ev_type == CMARK_EVENT_ENTER && cmark_node_get_type(cur) == CMARK_NODE_IMAGE) {
			MarkdownImage image;

			// Get image properties
			const char *url = cmark_node_get_url(cur);
			const char *title = cmark_node_get_title(cur);

			image.url = url ? url : "";
			image.title = title ? title : "";
			image.line_number = cmark_node_get_start_line(cur); // Native line tracking!

			// Get alt text from child text nodes
			cmark_node *child = cmark_node_first_child(cur);
			std::string alt_text;
			while (child) {
				if (cmark_node_get_type(child) == CMARK_NODE_TEXT) {
					const char *text = cmark_node_get_literal(child);
					if (text)
						alt_text += text;
				}
				child = cmark_node_next(child);
			}
			image.alt_text = alt_text;

			images.push_back(image);
		}
	}

	// Cleanup
	cmark_iter_free(iter);
	cmark_node_free(doc);
	cmark_parser_free(parser);

	return images;
}

std::vector<MarkdownTable> ExtractTables(const std::string &markdown_str_in) {
	std::vector<MarkdownTable> tables;

	if (markdown_str_in.empty()) {
		return tables;
	}
	// #58: frontmatter is document metadata, not body content. KeepLines pads the
	// removed region with newlines so line_number still points at the original
	// document rather than at the body's own numbering.
	const std::string markdown_str = StripFrontmatterKeepLines(markdown_str_in);

	// Tables come from cmark-gfm's GFM table extension -- the same parser
	// ParseBlocks uses (#21). There used to be a second, hand-rolled pipe-table
	// scanner here whose own comment called itself a fallback, so the same
	// document could yield different tables depending on which function you
	// called: it found "tables" inside fenced code blocks, missed tables inside
	// blockquotes and list items, missed tables written without leading pipes,
	// split cells on escaped `\|`, and accepted header/delimiter rows whose cell
	// counts disagreed (not a GFM table). One parser now serves both.
	//
	// The document is parsed whole, without stripping frontmatter, so
	// line_number is an absolute line in the input -- matching ExtractLinks and
	// ExtractImages, which also use cmark's native line tracking.
	EnsureCmarkExtensionsRegistered();
	cmark_parser *parser = cmark_parser_new(CMARK_OPT_DEFAULT);
	if (!parser) {
		return tables;
	}
	cmark_syntax_extension *table_ext = cmark_find_syntax_extension("table");
	if (table_ext) {
		cmark_parser_attach_syntax_extension(parser, table_ext);
	}
	cmark_parser_feed(parser, markdown_str.c_str(), markdown_str.length());
	cmark_node *doc = cmark_parser_finish(parser);
	cmark_parser_free(parser);
	if (!doc) {
		return tables;
	}

	cmark_iter *iter = cmark_iter_new(doc);
	if (!iter) {
		cmark_node_free(doc);
		return tables;
	}

	cmark_event_type ev_type;
	while ((ev_type = cmark_iter_next(iter)) != CMARK_EVENT_DONE) {
		if (ev_type != CMARK_EVENT_ENTER) {
			continue;
		}
		cmark_node *node = cmark_iter_get_node(iter);
		const char *type_string = cmark_node_get_type_string(node);
		if (!type_string || strcmp(type_string, "table") != 0) {
			continue;
		}

		MarkdownTable table;
		// Exact except when the table interrupts a paragraph, where cmark reports
		// the paragraph's first line instead of the header row's (#21 item 4).
		// Not fixable cleanly: the table_header child carries the same wrong
		// start_line, the interrupting paragraph node's own line numbers come back
		// as 0, and deriving the header line from the first body row is a
		// heuristic with no answer for a header-only table. Pinned in
		// test/sql/markdown_tables_edge_cases.test.
		table.line_number = static_cast<idx_t>(cmark_node_get_start_line(node));

		uint16_t n_columns = cmark_gfm_extensions_get_table_columns(node);
		table.num_columns = static_cast<idx_t>(n_columns);

		// Column alignments: cmark reports 0 (none), 'l', 'c' or 'r'. The
		// previous scanner ignored the delimiter row entirely and reported
		// every column as "left"; unset columns keep that default.
		table.alignments.assign(table.num_columns, "left");
		uint8_t *align = cmark_gfm_extensions_get_table_alignments(node);
		if (align) {
			for (idx_t c = 0; c < table.num_columns; c++) {
				switch (align[c]) {
				case 'c':
					table.alignments[c] = "center";
					break;
				case 'r':
					table.alignments[c] = "right";
					break;
				case 'l':
				default:
					table.alignments[c] = "left";
					break;
				}
			}
		}

		for (cmark_node *row = cmark_node_first_child(node); row; row = cmark_node_next(row)) {
			// cmark-gfm reports the header row as "table_header" in some
			// builds and as "table_row" with the is_header flag in others;
			// accept both, as ParseBlocks does.
			const char *row_type = cmark_node_get_type_string(row);
			if (!row_type || (strcmp(row_type, "table_row") != 0 && strcmp(row_type, "table_header") != 0)) {
				continue;
			}
			bool is_header =
			    cmark_gfm_extensions_get_table_row_is_header(row) != 0 || strcmp(row_type, "table_header") == 0;

			std::vector<std::string> cells;
			for (cmark_node *cell = cmark_node_first_child(row); cell; cell = cmark_node_next(cell)) {
				const char *cell_type = cmark_node_get_type_string(cell);
				if (!cell_type || strcmp(cell_type, "table_cell") != 0) {
					continue;
				}
				// Same cell text as ParseBlocks' table JSON: inline content
				// flattened to text, so both surfaces agree cell for cell.
				cells.push_back(GetInlineText(cell));
			}
			// cmark already normalises a row to the table's column count, but a
			// short row is padded here as well so the invariant holds for any
			// input.
			while (cells.size() < table.num_columns) {
				cells.push_back("");
			}

			if (is_header && table.headers.empty()) {
				table.headers = std::move(cells);
			} else {
				table.rows.push_back(std::move(cells));
			}
		}

		// A GFM table always has a header row; fall back to the column count if
		// cmark ever reports one without.
		if (table.headers.empty()) {
			table.headers.assign(table.num_columns, "");
		}
		table.num_rows = table.rows.size();
		tables.push_back(std::move(table));
	}

	cmark_iter_free(iter);
	cmark_node_free(doc);

	return tables;
}

//===--------------------------------------------------------------------===//
// Utility Functions
//===--------------------------------------------------------------------===//

std::string GenerateBreadcrumb(const std::string &markdown_content, const std::string &section_id,
                               const std::string &separator) {
	// Parse sections from markdown
	auto sections = ExtractSections(markdown_content, 1, 6, true);

	if (sections.empty()) {
		return "";
	}

	// Build a map of section_id -> section for quick lookup
	std::map<std::string, const MarkdownSection *> section_map;
	for (const auto &section : sections) {
		section_map[section.id] = &section;
	}

	// Find the target section
	auto it = section_map.find(section_id);
	if (it == section_map.end()) {
		return ""; // Section not found
	}

	// Walk up the parent chain to collect titles
	std::vector<std::string> titles;
	const MarkdownSection *current = it->second;

	while (current != nullptr) {
		titles.push_back(current->title);
		if (current->parent_id.empty()) {
			break;
		}
		auto parent_it = section_map.find(current->parent_id);
		current = (parent_it != section_map.end()) ? parent_it->second : nullptr;
	}

	// Reverse to get root-to-leaf order
	std::reverse(titles.begin(), titles.end());

	// Join with separator
	std::string result;
	for (size_t i = 0; i < titles.size(); i++) {
		if (i > 0) {
			result += separator;
		}
		result += titles[i];
	}

	return result;
}

bool ValidateInternalLink(const std::string &markdown_str, const std::string &link_target) {
	if (!StringUtil::StartsWith(link_target, "#")) {
		return true; // External link, assume valid
	}

	std::string section_id = link_target.substr(1);
	auto sections = ExtractHeadings(markdown_str);

	for (const auto &section : sections) {
		if (section.id == section_id) {
			return true;
		}
	}

	return false;
}

std::string NormalizeMarkdown(const std::string &markdown_str) {
	// Basic normalization - could be more sophisticated
	std::string normalized = markdown_str;

	// Normalize line endings using StringUtil
	StringUtil::Replace(normalized, "\r\n", "\n");
	StringUtil::Replace(normalized, "\r", "\n");

	// Note: Skip trailing whitespace removal for now as it requires regex
	// This can be implemented later if needed

	return normalized;
}

std::vector<MarkdownWikilink> ExtractWikilinks(const std::string &markdown_str_in) {
	std::vector<MarkdownWikilink> wikilinks;
	if (markdown_str_in.empty()) {
		return wikilinks;
	}
	// #58: frontmatter is document metadata, not body content. KeepLines pads the
	// removed region with newlines so line_number still points at the original
	// document rather than at the body's own numbering.
	const std::string markdown_str = StripFrontmatterKeepLines(markdown_str_in);

	// [[target]], [[target|alias]], [[target#heading]], [[target^block]], ![[embed]].
	// Linear scan (no std::regex — see #22 ReDoS hardening). Per "[[": read the target
	// (>=1 char, none of ] | # ^), an optional #/^ anchor (>=1 char, none of ] |), an
	// optional |alias (up to ]), then require a closing "]]". cmark-gfm does not parse
	// wiki links, so this is a lightweight standalone pass. Equivalent to the previous
	// regex (!?)\[\[([^\]\|#\^]+)((?:#|\^)[^\]\|]+)?(?:\|([^\]]*))?\]\].
	std::istringstream stream(markdown_str);
	std::string line;
	idx_t line_number = 0;
	while (std::getline(stream, line)) {
		line_number++;
		const size_t len = line.size();
		size_t i = 0;
		while (i + 1 < len) {
			if (!(line[i] == '[' && line[i + 1] == '[')) {
				i++;
				continue;
			}
			const size_t open = i;
			size_t j = open + 2;
			// target: >= 1 char, none of ] | # ^
			const size_t target_start = j;
			while (j < len && line[j] != ']' && line[j] != '|' && line[j] != '#' && line[j] != '^') {
				j++;
			}
			// First terminator after "[[". If this "[[" fails to form a link, every "[["
			// starting inside [open, target_stop) hits the same terminator and fails
			// identically, so we can resume here — keeping the scan O(n) (no re-scanning the
			// target on adversarial '[' runs). target_stop >= open+2, so i always advances.
			const size_t target_stop = j;
			bool matched = false;
			if (j > target_start) {
				std::string target = line.substr(target_start, j - target_start);
				std::string anchor;
				bool valid = true;
				// optional anchor: (# or ^) then >= 1 char, none of ] |
				if (j < len && (line[j] == '#' || line[j] == '^')) {
					const size_t anchor_start = j;
					j++; // consume # or ^
					const size_t body_start = j;
					while (j < len && line[j] != ']' && line[j] != '|') {
						j++;
					}
					if (j == body_start) {
						valid = false; // '#'/'^' with no body: the regex fails to match here
					} else {
						anchor = line.substr(anchor_start, j - anchor_start);
					}
				}
				// optional alias: | then any chars up to ]
				std::string alias;
				if (valid && j < len && line[j] == '|') {
					j++;
					const size_t alias_start = j;
					while (j < len && line[j] != ']') {
						j++;
					}
					alias = line.substr(alias_start, j - alias_start);
				}
				// require closing ]]
				if (valid && j + 1 < len && line[j] == ']' && line[j + 1] == ']') {
					MarkdownWikilink wl;
					wl.is_embed = (open > 0 && line[open - 1] == '!');
					wl.target = target;
					TrimWhitespace(wl.target); // trims in place and returns void
					wl.anchor = anchor;
					wl.alias = alias;
					TrimWhitespace(wl.alias);
					wl.line_number = line_number;
					wikilinks.push_back(wl);
					i = j + 2; // continue after the closing ]]
					matched = true;
				}
			}
			if (!matched) {
				i = target_stop; // skip the scanned target region (see target_stop note)
			}
		}
	}
	return wikilinks;
}

// Blank out inline code spans (`...`) so '#' inside them doesn't produce tags. Equivalent
// to std::regex_replace on `[^`]*` : each backtick-delimited span becomes a single space.
static std::string ScrubInlineCode(const std::string &line) {
	std::string scrubbed;
	scrubbed.reserve(line.size());
	size_t k = 0;
	while (k < line.size()) {
		if (line[k] == '`') {
			size_t close = line.find('`', k + 1);
			if (close != std::string::npos) {
				scrubbed += ' '; // replace `...` span with a single space
				k = close + 1;
				continue;
			}
			// no closing backtick: not a code span, keep the char literally
		}
		scrubbed += line[k];
		k++;
	}
	return scrubbed;
}

std::vector<MarkdownTag> ExtractTags(const std::string &markdown_str_in) {
	std::vector<MarkdownTag> tags;
	if (markdown_str_in.empty()) {
		return tags;
	}

	// A leading BOM is not whitespace, so without this the '#' of a first-line
	// tag looks preceded by a non-space character and the tag is missed (#21).
	// #58: frontmatter is document metadata, not body content. KeepLines keeps
	// line_number pointing at the original document. Applied before the BOM skip
	// so the two do not have to reason about each other's offsets.
	const std::string fm_stripped = StripFrontmatterKeepLines(markdown_str_in);
	const size_t bom = SkipBOM(fm_stripped);
	const std::string bom_stripped = bom ? fm_stripped.substr(bom) : std::string();
	const std::string &markdown_str = bom ? bom_stripped : fm_stripped;

	// Inline #tag / #nested/tag. v1 limitations (documented): tags inside link URLs or
	// wikilink targets are not suppressed; fenced code blocks and inline code spans are.
	// Linear scan (no std::regex — see #22 ReDoS hardening). A tag is '#' preceded by
	// start-of-line or whitespace, then a letter/_ and tag chars (allowing nested '/'),
	// excluding pure-numeric (#123) to avoid issue/anchor false positives.
	std::istringstream stream(markdown_str);
	std::string line;
	idx_t line_number = 0;
	bool in_fence = false;
	while (std::getline(stream, line)) {
		line_number++;
		// Fence toggle: optional leading whitespace then ``` or ~~~.
		size_t f = 0;
		while (f < line.size() && std::isspace(static_cast<unsigned char>(line[f]))) {
			f++;
		}
		if (line.compare(f, 3, "```") == 0 || line.compare(f, 3, "~~~") == 0) {
			in_fence = !in_fence;
			continue;
		}
		if (in_fence) {
			continue;
		}
		const std::string scrubbed = ScrubInlineCode(line);
		for (size_t k = 0; k < scrubbed.size(); k++) {
			if (scrubbed[k] != '#') {
				continue;
			}
			// '#' must be at start-of-line or preceded by whitespace.
			if (k > 0 && !std::isspace(static_cast<unsigned char>(scrubbed[k - 1]))) {
				continue;
			}
			size_t t = k + 1;
			if (t >= scrubbed.size()) {
				continue;
			}
			const char c0 = scrubbed[t];
			if (!(std::isalpha(static_cast<unsigned char>(c0)) || c0 == '_')) {
				continue; // first tag char must be a letter or underscore
			}
			const size_t tag_start = t;
			while (t < scrubbed.size()) {
				const char c = scrubbed[t];
				if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '/' || c == '-') {
					t++;
				} else {
					break;
				}
			}
			MarkdownTag tag;
			tag.tag = scrubbed.substr(tag_start, t - tag_start);
			tag.line_number = line_number;
			tags.push_back(tag);
			k = t - 1; // resume after the tag (the for-loop's ++ advances to t)
		}
	}
	return tags;
}

} // namespace markdown_utils

} // namespace duckdb
