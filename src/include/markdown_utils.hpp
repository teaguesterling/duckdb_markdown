#pragma once

#include "duckdb.hpp"
#include <string>
#include <vector>

namespace duckdb {

namespace markdown_utils {

//===--------------------------------------------------------------------===//
// Markdown Flavor Settings
//===--------------------------------------------------------------------===//

enum class MarkdownFlavor {
	GFM,          // GitHub Flavored Markdown (default)
	COMMONMARK,   // Standard CommonMark
	MULTIMARKDOWN // Extended features
};

//===--------------------------------------------------------------------===//
// Section Structure
//===--------------------------------------------------------------------===//

struct MarkdownSection {
	std::string id;           // Stable section identifier
	std::string section_path; // Full hierarchical path (e.g., "parent/child/grandchild")
	int level;                // Heading level (1-6)
	std::string title;        // Heading text
	std::string content;      // Section content (including subsections)
	std::string parent_id;    // Parent section ID (empty for top-level)
	idx_t position;           // Position within parent
	idx_t start_line;         // Starting line number
	idx_t end_line;           // Ending line number
};

struct MarkdownMetadata {
	std::string title;
	std::string description;
	std::vector<std::string> tags;
	std::string date;
	std::map<std::string, std::string> custom_fields;
};

struct MarkdownStats {
	idx_t word_count;
	idx_t char_count;
	idx_t line_count;
	idx_t heading_count;
	idx_t code_block_count;
	idx_t link_count;
	double reading_time_minutes; // Estimated reading time
};

//===--------------------------------------------------------------------===//
// Core Conversion Functions
//===--------------------------------------------------------------------===//

// Convert Markdown to HTML
std::string MarkdownToHTML(const std::string &markdown_str, MarkdownFlavor flavor = MarkdownFlavor::GFM);

// Convert Markdown to plain text (for FTS)
std::string MarkdownToText(const std::string &markdown_str);

// Extract frontmatter metadata
MarkdownMetadata ExtractMetadata(const std::string &markdown_str);

// Extract raw frontmatter YAML content (without --- delimiters)
// Returns empty string if no frontmatter found
std::string ExtractRawFrontmatter(const std::string &markdown_str);

// Strip frontmatter from markdown content, returning only the body
// This is needed because cmark-gfm doesn't understand YAML frontmatter
std::string StripFrontmatter(const std::string &markdown_str);

// Like StripFrontmatter, but replaces the removed region with the same number of
// newlines rather than deleting it: byte offsets shift, LINE numbers do not.
// Extractors that report line_number use this; md_stats deliberately does not.
std::string StripFrontmatterKeepLines(const std::string &markdown_str);

// Convert metadata to DuckDB MAP value
Value MetadataToMap(const MarkdownMetadata &metadata);

// Calculate document statistics.
//
// `exact` selects how the three *structural* counts -- heading_count,
// code_block_count and link_count -- are obtained (#21):
//
//   false (default): the historical line/character scanners. Kept bit-for-bit
//     so md_stats(doc) never changes under existing callers. They count '```'
//     fences in pairs and match a literal "[text](target)" anywhere in the
//     document, so they see links inside code, count images as links, and miss
//     reference links, autolinks, setext headings, indented code and ~~~ fences.
//
//   true: counted from cmark's AST, so they agree with what this extension's
//     own extraction functions already report -- link_count equals
//     len(md_extract_links(doc)) and code_block_count equals
//     len(md_extract_code_blocks(doc)).
//
// word_count, char_count, line_count and reading_time_minutes are textual
// measures with no AST counterpart and are identical under both.
MarkdownStats CalculateStats(const std::string &markdown_str, bool exact = false);

//===--------------------------------------------------------------------===//
// Section Parsing
//===--------------------------------------------------------------------===//

// Content mode for section extraction
// - "minimal": Content between heading and NEXT heading (any level)
// - "full": Content until next same-or-higher level heading (includes subsections)
// - "smart": Adaptive - include small subsections, summarize large ones

// Parse document into sections
std::vector<MarkdownSection> ParseSections(const std::string &markdown_str, int32_t min_level = 1,
                                           int32_t max_level = 6, bool include_content = true,
                                           const std::string &content_mode = "minimal", idx_t max_content_length = 0);

// Generate stable section IDs
std::string GenerateSectionId(const std::string &heading_text,
                              const std::unordered_map<std::string, int32_t> &id_counts);

// The id ParseBlocks gives a heading whose text is this markdown (#120).
std::string HeadingTextSlug(const std::string &heading_markdown);

// The position of the `{` the reader would read as trailing attributes, or npos.
size_t TrailingAttributesStart(const std::string &text);

// Extract specific section by ID
// include_subsections: true = 'full' mode, false = 'minimal' mode
std::string ExtractSection(const std::string &markdown_str, const std::string &section_id,
                           bool include_subsections = false);

//===--------------------------------------------------------------------===//
// Block-Level Document Representation
//===--------------------------------------------------------------------===//

struct MarkdownBlock {
	// 'block' or 'inline' (structured inline children). These are the only two
	// this reader produces; the vocabulary's third kind, 'value', carries
	// document metadata and has no emission path here. Not a definition of the
	// valid set -- a writer that treats "not inline" as "block" renders metadata
	// as body prose, which is what that reading cost this extension.
	std::string kind = "block";
	std::string block_type; // heading, paragraph, code, blockquote, list, table, image, hr, html, raw, frontmatter
	std::string content;    // Primary content ("" for containers with structured children)
	int32_t level;          // Heading level (1-6), nesting depth, or 0
	std::string encoding;   // text, json, yaml, base64
	std::map<std::string, std::string> attributes; // language, id, class, etc.
	int32_t block_order;                           // Optional ordering for table storage
};

// Thrown by ParseBlocks when the attributes its divs copy onto blocks pass the
// cap. DELIBERATELY NOT A std::exception, as MarkdownFileTooLarge is: the readers
// skip a file on `catch (const std::exception &)`, and a limit the reader sets is
// not an unreadable file. Each caller must catch it and raise a user error.
struct DivAttributeCapExceeded {
	unsigned long long maximum_bytes;
	std::string Message() const {
		return "Markdown div attributes copied onto blocks exceed " + std::to_string(maximum_bytes) + " bytes";
	}
};

// Parse document into blocks (block-level AST). When structured_inlines is true,
// formatted paragraphs/headings emit their rich text as kind='inline' child
// blocks (bold/italic/code/link/text at level+1) instead of markdown-in-content;
// a block whose inline content is a single plain-text run keeps that text in
// `content` (per the duck_blocks spec's content rules).
std::vector<MarkdownBlock> ParseBlocks(const std::string &markdown_str, bool structured_inlines = false);

//===--------------------------------------------------------------------===//
// Content Extraction
//===--------------------------------------------------------------------===//

struct CodeBlock {
	std::string language;
	std::string code;
	idx_t line_number;
	std::string info_string; // Full info string after language
};

struct MarkdownLink {
	std::string text;
	std::string url;
	std::string title;
	bool is_reference;
	idx_t line_number;
};

struct MarkdownImage {
	std::string alt_text;
	std::string url;
	std::string title;
	idx_t line_number;
};

// Obsidian / wiki-style inline elements (not part of CommonMark, so cmark-gfm does
// not see them — extracted with a line-by-line regex pass, like the reference-link scan).
struct MarkdownWikilink {
	std::string target; // [[target]] — the page/note name (before #, ^, |)
	std::string alias;  // [[target|alias]] — display text, "" if none
	std::string anchor; // [[target#heading]] -> "#heading", [[target^block]] -> "^block", "" if none
	bool is_embed;      // ![[...]] transclusion
	idx_t line_number;
};

struct MarkdownTag {
	std::string tag; // #tag / #nested/tag — without the leading '#'
	idx_t line_number;
};

struct MarkdownTable {
	std::vector<std::string> headers;           // Table headers
	std::vector<std::string> alignments;        // Column alignments (left, right, center)
	std::vector<std::vector<std::string>> rows; // Table data rows
	idx_t line_number;
	idx_t num_columns;
	idx_t num_rows;
};

// Extract code blocks
std::vector<CodeBlock> ExtractCodeBlocks(const std::string &markdown_str, const std::string &language_filter = "");

// Extract sections using cmark-gfm AST (replacement for regex-based ParseSections)
std::vector<MarkdownSection> ExtractSections(const std::string &markdown_str, int32_t min_level = 1,
                                             int32_t max_level = 6, bool include_content = true,
                                             const std::string &content_mode = "minimal", idx_t max_content_length = 0);

// Extract links
std::vector<MarkdownLink> ExtractLinks(const std::string &markdown_str);

// Extract images
std::vector<MarkdownImage> ExtractImages(const std::string &markdown_str);

// Extract Obsidian/wiki-style links: [[target]], [[target|alias]], [[target#heading]],
// [[target^block]], and embeds ![[...]]. Linear scan, line-by-line (no std::regex).
std::vector<MarkdownWikilink> ExtractWikilinks(const std::string &markdown_str);

// Extract inline #tags (including #nested/tags), skipping fenced code blocks and inline code.
std::vector<MarkdownTag> ExtractTags(const std::string &markdown_str);

// Extract tables
std::vector<MarkdownTable> ExtractTables(const std::string &markdown_str);

// Extract headings for TOC
std::vector<MarkdownSection> ExtractHeadings(const std::string &markdown_str, int32_t max_level = 6);

//===--------------------------------------------------------------------===//
// Utility Functions
//===--------------------------------------------------------------------===//

// UTF-8-safe whitespace trim. Use this instead of StringUtil::Trim on anything
// derived from document text.
//
// Issue #32: duckdb::StringUtil::RTrim scans backwards with the predicate
// `[](char ch) { return ch > 0 && !CharacterIsSpace(ch); }` (duckdb/src/common/
// string_util.cpp:97-100). `char` is signed on x86-64 and on Apple's arm64 ABI,
// so every UTF-8 continuation/lead byte >= 0x80 is negative, fails `ch > 0`, and
// is treated as "keep trimming". A cell ending in `é` (C3 A9) lost both bytes; a
// cell holding only `🎆` (F0 9F 8E 86) was erased entirely. Silent, and only
// visible when the *last* byte of the string is non-ASCII.
//
// This version only ever removes the six ASCII whitespace bytes, by explicit
// comparison, so it is independent of char signedness, <cctype> and the locale.
inline bool IsAsciiSpace(char c) {
	return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

inline void TrimWhitespace(std::string &str) {
	size_t begin = 0;
	size_t end = str.size();
	while (begin < end && IsAsciiSpace(str[begin])) {
		begin++;
	}
	while (end > begin && IsAsciiSpace(str[end - 1])) {
		end--;
	}
	if (begin != 0 || end != str.size()) {
		str = str.substr(begin, end - begin);
	}
}

// Generate breadcrumb path for a section (returns "Title1 > Title2 > Title3" format)
// Parameters: markdown_content - the markdown document
//             section_id - the target section ID (lowercase)
//             separator - the separator between titles (default " > ")
std::string GenerateBreadcrumb(const std::string &markdown_content, const std::string &section_id,
                               const std::string &separator = " > ");

// Validate internal links
bool ValidateInternalLink(const std::string &markdown_str, const std::string &link_target);

// Normalize Markdown content
std::string NormalizeMarkdown(const std::string &markdown_str);

} // namespace markdown_utils

} // namespace duckdb
