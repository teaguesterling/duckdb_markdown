#include <set>
#include "markdown_reader.hpp"
#include "duckdb_compat.hpp"
#include "markdown_copy.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/replacement_scan.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include <algorithm>

namespace duckdb {

//===--------------------------------------------------------------------===//
// Markdown File Name Recognition
//===--------------------------------------------------------------------===//

//! The final component of a path, i.e. everything after the last separator.
static string PathFileName(const string &path) {
	auto sep_pos = path.find_last_of("/\\");
	return sep_pos == string::npos ? path : path.substr(sep_pos + 1);
}

//! Lowercased extension of a file name ("" when it has none).
static string LowerExtension(const string &file_name) {
	auto dot_pos = file_name.find_last_of('.');
	if (dot_pos == string::npos) {
		return string();
	}
	// ASCII-only: a path byte >= 0x80 is negative as a signed char, which ::tolower
	// is not defined for.
	return StringUtil::Lower(file_name.substr(dot_pos + 1));
}

static bool IsMarkdownExtension(const string &extension) {
	return extension == "md" || extension == "markdown";
}

//! Where the query of a git:// URI starts, in duck_tails' grammar (issue #107).
static constexpr const char *GIT_REF_QUERY = "?ref=";

//! Does this path name a markdown file?
//!
//! Virtual filesystems supplied by other extensions decorate the path with a
//! revision, query or fragment (`git://docs/SCHEMAS.md@HEAD`, `...md?version=2`,
//! `...md#frag`), so the raw suffix is not `.md` even though the file behind it is
//! markdown (issue #31). Several spellings of the file name are therefore tried:
//! the literal one first, then the ones with VFS decoration removed. Testing the
//! literal name first, and only adding spellings after it, means this check can
//! only ever accept more than the plain suffix test did -- a local file that
//! genuinely contains '@', '?' or '#' in its name, such as `my@file.md`, is still
//! matched on its literal name and is never newly rejected.
//!
//! The test is on the name alone, with one exception: a git:// path with no
//! `?ref=` is handed to `fs.CanonicalizePath`, which cannot throw out of here. For
//! such a path the answer depends on whether duck_tails is loaded. No other path,
//! such as an unresolved table name in the replacement scan, reaches `fs`.
static bool IsMarkdownFileName(FileSystem &fs, const string &path) {
	// 1. The literal file name.
	if (IsMarkdownExtension(LowerExtension(PathFileName(path)))) {
		return true;
	}

	// 2. duck_tails' git:// grammar (issue #107): the query starts at the first
	//    `?ref=`, and everything before it is the path, verbatim -- a '#' or '@'
	//    there is part of the file name. A ref may hold '/', so the cut comes
	//    before the final component is taken. A path in the deprecated `@rev` form
	//    is first given to the filesystem, whose CanonicalizePath duck_tails
	//    overrides to move the revision into `?ref=` without loss; only a result
	//    that is still a git:// path is used.
	auto spelling = path;
	if (StringUtil::StartsWith(path, "git://") && path.find(GIT_REF_QUERY) == string::npos) {
		try {
			auto canonical = fs.CanonicalizePath(path);
			if (StringUtil::StartsWith(canonical, "git://")) {
				spelling = canonical;
			}
		} catch (const std::exception &) {
			// No canonical spelling: the rules below still apply to the path as written.
		}
	}
	auto ref_pos = spelling.find(GIT_REF_QUERY);
	if (ref_pos != string::npos && IsMarkdownExtension(LowerExtension(PathFileName(spelling.substr(0, ref_pos))))) {
		return true;
	}

	// 3. The same name with VFS decoration stripped. A query or fragment terminates
	//    the path (RFC 3986) so it is cut from the whole string, while a '@revision'
	//    suffix is cut from the final component only -- that way the '@' of a URI
	//    authority such as `sftp://user@host/doc.md` is never mistaken for
	//    decoration. Only this recognition test sees the stripped name -- the file is
	//    always opened under the original, fully decorated path.
	auto query_pos = path.find_first_of("?#");
	auto undecorated = PathFileName(query_pos == string::npos ? path : path.substr(0, query_pos));
	auto revision_pos = undecorated.find_last_of('@');
	if (revision_pos != string::npos && IsMarkdownExtension(LowerExtension(undecorated.substr(0, revision_pos)))) {
		return true;
	}

	// 4. A reflog revision (`name.md@HEAD@{0}`) is one revision: the separator is the
	//    last '@' that is not followed by '{' (issue #107).
	auto separator = undecorated.size();
	while ((separator = undecorated.find_last_of('@', separator - 1)) != string::npos) {
		if (separator + 1 >= undecorated.size() || undecorated[separator + 1] != '{') {
			return IsMarkdownExtension(LowerExtension(undecorated.substr(0, separator)));
		}
		if (separator == 0) {
			break;
		}
	}
	return IsMarkdownExtension(LowerExtension(undecorated));
}

//===--------------------------------------------------------------------===//
// File Path Resolution
//===--------------------------------------------------------------------===//

vector<string> MarkdownReader::GetFiles(ClientContext &context, const Value &path_value, bool ignore_errors) {
	auto &fs = FileSystem::GetFileSystem(context);
	vector<string> result;
	// Paths the caller named that exist. The reader name is the caller's word that the format is
	// markdown, so such a path with no suffix at all (`data:,...`, `mcp://x/y`) is not refused (#100).
	std::set<string> named_files;

	// Helper lambda to handle individual file paths
	auto processPath = [&](const string &markdown_path) {
		// First: check if we're dealing with just a single file that exists
		if (fs.FileExists(markdown_path)) {
			result.push_back(markdown_path);
			named_files.insert(markdown_path);
			return;
		}

		// Second: attempt to use the path as a glob
		auto glob_files = GetGlobFiles(context, markdown_path);
		if (glob_files.size() > 0) {
			result.insert(result.end(), glob_files.begin(), glob_files.end());
			return;
		}

		// Third: if it looks like a directory, try to glob out all of the markdown children
		if (StringUtil::EndsWith(markdown_path, "/")) {
			auto md_files = GetGlobFiles(context, fs.JoinPath(markdown_path, "*.md"));
			auto markdown_files = GetGlobFiles(context, fs.JoinPath(markdown_path, "*.markdown"));
			result.insert(result.end(), md_files.begin(), md_files.end());
			result.insert(result.end(), markdown_files.begin(), markdown_files.end());
			return;
		}

		// Fourth: check if it's a directory (without trailing slash)
		try {
			if (fs.DirectoryExists(markdown_path)) {
				auto md_files = GetGlobFiles(context, fs.JoinPath(markdown_path, "*.md"));
				auto markdown_files = GetGlobFiles(context, fs.JoinPath(markdown_path, "*.markdown"));
				result.insert(result.end(), md_files.begin(), md_files.end());
				result.insert(result.end(), markdown_files.begin(), markdown_files.end());
				return;
			}
		} catch (const NotImplementedException &) {
			// File system doesn't support directory existence checking
		}

		if (ignore_errors) {
			return;
		} else if (markdown_path.find("://") != string::npos && markdown_path.find("file://") != 0) {
			throw InvalidInputException("Remote file does not exist or is not accessible: %s", markdown_path);
		} else {
			throw InvalidInputException("File or directory does not exist: %s", markdown_path);
		}
	};

	// Handle list of files
	if (path_value.type().id() == LogicalTypeId::LIST) {
		auto &file_list = ListValue::GetChildren(path_value);
		for (auto &file_value : file_list) {
			if (file_value.type().id() == LogicalTypeId::VARCHAR) {
				processPath(file_value.ToString());
			} else {
				throw InvalidInputException("File list must contain string values");
			}
		}
	} else if (path_value.type().id() == LogicalTypeId::VARCHAR) {
		// Handle string path (file, glob pattern, or directory)
		processPath(path_value.ToString());
	} else {
		throw InvalidInputException("Path must be a string or list of strings");
	}

	// Filter for markdown files and validate existence
	vector<string> markdown_files;

	for (const auto &file : result) {
		// Check if the file names a markdown file (tolerating VFS decoration)
		if (IsMarkdownFileName(fs, file) ||
		    (named_files.count(file) && LowerExtension(PathFileName(file)).empty())) {
			try {
				if (fs.FileExists(file)) {
					markdown_files.push_back(file);
				} else if (!ignore_errors) {
					throw InvalidInputException("File does not exist: %s", file);
				}
			} catch (const NotImplementedException &) {
				// File system doesn't support file existence checking, assume it exists
				markdown_files.push_back(file);
			}
		} else if (!ignore_errors) {
			throw InvalidInputException("File is not a markdown file: %s", file);
		}
	}

	// Sort files for consistent output
	std::sort(markdown_files.begin(), markdown_files.end());

	return markdown_files;
}

//===--------------------------------------------------------------------===//
// Glob File Handling
//===--------------------------------------------------------------------===//

vector<string> MarkdownReader::GetGlobFiles(ClientContext &context, const string &pattern) {
	auto &fs = FileSystem::GetFileSystem(context);
	vector<string> result;
	bool supports_directory_exists;
	bool is_directory;

	// Don't bother if we can't identify a glob pattern
	try {
		if (!fs.HasGlob(pattern)) {
			return result;
		}
	} catch (const NotImplementedException &) {
		return result;
	}

	// Check this once up-front and save the FS feature
	try {
		is_directory = fs.DirectoryExists(pattern);
		supports_directory_exists = true;
	} catch (const NotImplementedException &) {
		is_directory = false;
		supports_directory_exists = false;
	}

	// Given a glob path, add any file results (ignoring directories)
	try {
		for (auto &file : fs.Glob(pattern)) {
			if (!supports_directory_exists) {
				// If we can't check for directories, just add it
				result.push_back(file.path);
			} else {
				try {
					if (!fs.DirectoryExists(file.path)) {
						result.push_back(file.path);
					}
				} catch (const NotImplementedException &) {
					// Assume it's a file if we can't check
					result.push_back(file.path);
				}
			}
		}
	} catch (const NotImplementedException &) {
		// No glob support
	}

	return result;
}

//===--------------------------------------------------------------------===//
// File Reading
//===--------------------------------------------------------------------===//

string MarkdownReader::ReadMarkdownFile(ClientContext &context, const string &file_path,
                                        const MarkdownReadOptions &options) {
	auto &fs = FileSystem::GetFileSystem(context);

	// Read file content
	auto file_handle = fs.OpenFile(file_path, FileOpenFlags::FILE_FLAGS_READ);
	const auto file_size = fs.GetFileSize(*file_handle);

	// Check file size.
	//
	// Throws MarkdownFileTooLarge rather than InvalidInputException so the three
	// callers can tell a user-configured limit apart from a file they simply could
	// not read. Each caller raises for both, with a message suited to each; the
	// cap is the user's own instruction, so it gets its own handler.
	// See the type's comment in markdown_reader.hpp.
	if (options.maximum_file_size > 0) {
		if (file_size > options.maximum_file_size) {
			// static_cast is REQUIRED, not cosmetic: fs.GetFileSize() returns int64_t
			// and braced aggregate initialisation forbids a narrowing conversion to
			// idx_t. gcc accepts it with a warning, so a Linux build and even
			// `g++ -fsyntax-only` pass; clang and MSVC reject it outright, which took
			// out seven platform legs (macOS x2, Wasm x3, Windows x2) plus two v2.0
			// legs while linux_amd64 and linux_arm64 stayed green. Catch it locally
			// with -Werror=narrowing.
			//
			// Safe here: this branch runs only when file_size > maximum_file_size,
			// and maximum_file_size is unsigned and non-zero, so file_size > 0.
			throw MarkdownFileTooLarge {file_path, static_cast<idx_t>(file_size), options.maximum_file_size};
		}
	}

	string content;
	content.resize(file_size);

	fs.Read(*file_handle, reinterpret_cast<void *>(content.data()), file_size);

	// Normalize content if requested
	if (options.normalize_content) {
		content = markdown_utils::NormalizeMarkdown(content);
	}

	return content;
}

//===--------------------------------------------------------------------===//
// Section Processing
//===--------------------------------------------------------------------===//

vector<markdown_utils::MarkdownSection> MarkdownReader::ProcessSections(const string &content,
                                                                        const MarkdownReadOptions &options) {
	// Strip frontmatter before parsing - cmark-gfm doesn't understand YAML frontmatter
	// and will incorrectly interpret --- as setext heading underlines
	string body = markdown_utils::StripFrontmatter(content);

	// Calculate effective max_level based on max_depth
	// max_depth is relative to min_level (depth 1 = only min_level headings)
	int32_t effective_max_level = std::min(options.max_level, options.min_level + options.max_depth - 1);

	return markdown_utils::ParseSections(body, options.min_level, effective_max_level, options.include_content,
	                                     options.content_mode, options.max_content_length);
}

//===--------------------------------------------------------------------===//
// Replacement Scan Support
//===--------------------------------------------------------------------===//

unique_ptr<TableRef> MarkdownReader::ReadMarkdownReplacement(ClientContext &context, ReplacementScanInput &input,
                                                             optional_ptr<ReplacementScanData> data) {
	auto &table_name = input.table_name;
	auto &fs = FileSystem::GetFileSystem(context);

	// Check if this looks like a markdown file or pattern
	bool is_markdown_file = IsMarkdownFileName(fs, table_name);

	// Check if this is a glob pattern that might contain markdown files
	bool is_glob_pattern = false;
	try {
		is_glob_pattern = fs.HasGlob(table_name);
	} catch (const NotImplementedException &) {
		// File system doesn't support glob detection
		is_glob_pattern = false;
	}

	if (is_markdown_file || is_glob_pattern) {
		// Create read_markdown function call
		vector<unique_ptr<ParsedExpression>> children;
		children.push_back(CompatConstant(Value(table_name)));

		auto function_expr = make_uniq<FunctionExpression>("read_markdown", std::move(children));
		auto result = make_uniq<TableFunctionRef>();
		result->function = std::move(function_expr);

		// Set alias for non-glob patterns
		if (!is_glob_pattern) {
			result->alias = CompatMakeName(fs.ExtractBaseName(table_name));
		}

		return std::move(result);
	}

	return nullptr;
}

//===--------------------------------------------------------------------===//
// Copy Support
//===--------------------------------------------------------------------===//

void RegisterMarkdownCopyFunctions(ExtensionLoader &loader) {
	MarkdownCopyFunction::Register(loader);
}

} // namespace duckdb
