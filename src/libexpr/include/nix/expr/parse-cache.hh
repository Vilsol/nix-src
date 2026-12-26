#pragma once
///@file

#include "nix/expr/expr-encoding.hh"
#include "nix/util/ref.hh"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace nix {

/**
 * A cache on disk with the parsed form of Nix files, for all evaluators of the user.
 *
 * It is a directory of files that never change once they have their final name. Each is written by one evaluator, with
 * everything that this evaluator didn't find in the others, and sometimes takes over the contents of smaller ones. So
 * nothing has to be locked. Everything in the files can be recognised as valid on its own (see `Entry`), and errors of
 * any kind only lead to files being parsed again.
 */
class ParseCache
{
public:
    /**
     * The identity of some file contents, or of a file in a source that can't change. Depends on everything else that
     * has an influence on the result of parsing, too.
     */
    typedef std::array<uint8_t, 32> Key;

    /**
     * @param context Everything besides the contents that parsing depends on.
     * @param maxSize The maximum size of the directory in bytes.
     */
    static ref<ParseCache> create(std::string_view context, uint64_t maxSize);

    virtual ~ParseCache() {}

    virtual Key keyOfContents(std::string_view contents) = 0;

    /**
     * `fingerprint` and `path` together have to determine the contents.
     */
    virtual Key keyOfFile(std::string_view fingerprint, const CanonPath & path) = 0;

    /**
     * Returns the encoded expression for `key`, in memory from `memory`.
     */
    virtual std::optional<std::string_view> find(const Key & key, std::pmr::memory_resource & memory) = 0;

    /**
     * Remember that the file `file` has the contents `contents`.
     */
    virtual void addFile(const Key & file, const Key & contents) = 0;

    /**
     * Add an expression, which is encoded by another thread.
     */
    virtual void add(const Key & contents, const Expr & expr, ParserRecord && record, const SymbolTable & symbols) = 0;

    /**
     * Write everything that was added to disk, unless it's less than `minSize` bytes.
     */
    virtual void flush(uint64_t minSize = 0) noexcept = 0;
};

} // namespace nix
