/*
 * RelEngine.h - Plan I: the hidama relational-logic evaluator, carved out of the fdbserver workload
 * into libnetphys and made generic over the NetphysTxn concept (seam A). This is a MOVE: the logic -
 * goal-directed (top-down / SLD), fuel-bounded, depth-bounded least fixpoint over multi-valued binary
 * EDB relations plus the `ext_of` builtin, key-ordered and therefore bit-identical under Sim2/BUGGIFY -
 * is verbatim from RelEngine.cpp. The one systematic edit the carve mandates is the seam swap:
 *   Transaction*            -> Txn&                              (seam A, co_await'd)
 *   Future<Void>            -> typename Txn::template Result<Unit>
 *   Key / Value / StringRef -> ByteString / ByteView            (std owns the bytes)
 *   Optional<Value>         -> std::optional<ByteString>
 *   RangeResult/KeyValueRef -> netphys::RangeResult / KeyValue
 *   strinc / KeyRangeRef    -> a local strinc + the (begin, endExclusive, limit) getRange shape
 * so it names no flow / fdbclient type and compiles into libnetphys's flow-free closure. It is a
 * template (header-only), instantiated by whoever links it: the gate over the Flow Transaction adapter,
 * netphysd over the libfdb_c adapter.
 *
 * Rule serialization (value stored under the tuple key ("rule", headPredicate, id)), unchanged:
 *   Rule     := u8 bodyCount, Literal head, Literal body[bodyCount]
 *   Literal  := u8 predicateLength, predicate[predicateLength], u8 argumentCount, Term argument[argCount]
 *   Term     := u8 kind; kind 0 (variable) => u8 variableIndex; kind 1 (constant) => u16 length, bytes
 * Keyspaces (FDB string tuples; the engine owns key encoding):
 *   ("edb",  <relation>, <arg0>, <arg1>) -> ""   a binary EDB fact, multi-valued, enumerable by arg0
 *   ("edbr", <relation>, <arg1>, <arg0>) -> ""   its reverse index, enumerable by arg1 (Zanzibar-style)
 *   ("rule", <headPred>, <id>)           -> <serialized Rule>   an IDB rule
 *   ("asset", <name>, <sha256>, <chunkIndexBE8>) -> <bytes>     a content-addressed blob, ordered fold
 */
#ifndef FDBSERVER_NETPHYS_RELENGINE_H
#define FDBSERVER_NETPHYS_RELENGINE_H
#pragma once

#include "fdbserver/netphys/INetphysTxn.h"

#include <coroutine> // the evaluator is co_await-based; libnetphys must not lean on a consumer for this
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace netphys {
namespace releng {

// --- the parsed rule shapes (pure; no Txn / flow) -----------------------------------------------
struct Term {
	bool isVariable = false;
	int variableIndex = 0;
	ByteString constant;
};
struct Literal {
	std::string predicate;
	std::vector<Term> arguments;
};
struct Rule {
	Literal head;
	std::vector<Literal> body;
	int variableCount = 0;
};
using Bindings = std::vector<std::optional<ByteString>>;

// --- FDB string-tuple encoding (the engine owns keys; 0x00 escaped as 0x00 0xff) ----------------
inline void encodeElement(std::string& out, ByteView element) {
	out.push_back('\x02');
	for (size_t i = 0; i < element.size(); i++) {
		out.push_back((char)element[i]);
		if (element[i] == 0)
			out.push_back('\xff');
	}
	out.push_back('\x00');
}
inline ByteString encodeTuple(std::vector<ByteView> const& elements) {
	std::string encoded;
	for (ByteView element : elements)
		encodeElement(encoded, element);
	return encoded;
}
// The lexicographic successor of `prefix`, so [prefix, strinc(prefix)) is the prefix range (FDB strinc).
inline ByteString strinc(ByteView prefix) {
	ByteString out(prefix);
	while (!out.empty() && (uint8_t)out.back() == 0xff)
		out.pop_back();
	if (!out.empty())
		out.back() = (char)((uint8_t)out.back() + 1);
	return out;
}
// Decode the one string tuple element that `key` adds after `prefix` (reverses encodeElement).
inline ByteString decodeTrailingElement(ByteView key, ByteView prefix) {
	if (key.size() < prefix.size() + 1 || key[prefix.size()] != '\x02')
		return ByteString();
	std::string out;
	for (size_t i = prefix.size() + 1; i < key.size();) {
		uint8_t byte = (uint8_t)key[i];
		if (byte == 0x00) {
			if (i + 1 < key.size() && (uint8_t)key[i + 1] == 0xff) {
				out.push_back('\x00');
				i += 2;
				continue;
			}
			break; // terminator
		}
		out.push_back((char)byte);
		i++;
	}
	return out;
}

// --- Rule deserialization ------------------------------------------------------------------------
struct ByteReader {
	const uint8_t* position;
	const uint8_t* end;
	bool ok = true;
	uint8_t readByte() {
		if (position >= end) {
			ok = false;
			return 0;
		}
		return *position++;
	}
	uint16_t readUint16() {
		uint16_t low = readByte(), high = readByte();
		return (uint16_t)(low | (high << 8));
	}
	ByteString readBytes(int count) {
		if (position + count > end) {
			ok = false;
			return ByteString();
		}
		ByteString result((const char*)position, (size_t)count);
		position += count;
		return result;
	}
};
inline Term readTerm(ByteReader& reader, int& variableCount) {
	Term term;
	uint8_t kind = reader.readByte();
	if (kind == 0) {
		term.isVariable = true;
		term.variableIndex = reader.readByte();
		if (term.variableIndex + 1 > variableCount)
			variableCount = term.variableIndex + 1;
	} else {
		term.isVariable = false;
		term.constant = reader.readBytes(reader.readUint16());
	}
	return term;
}
inline Literal readLiteral(ByteReader& reader, int& variableCount) {
	Literal literal;
	int predicateLength = reader.readByte();
	ByteString predicateBytes = reader.readBytes(predicateLength);
	literal.predicate.assign(predicateBytes.data(), predicateBytes.size());
	int argumentCount = reader.readByte();
	for (int i = 0; i < argumentCount && reader.ok; i++)
		literal.arguments.push_back(readTerm(reader, variableCount));
	return literal;
}
inline bool deserializeRule(ByteView serialized, Rule& out) {
	ByteReader reader{ (const uint8_t*)serialized.data(), (const uint8_t*)serialized.data() + serialized.size() };
	int bodyCount = reader.readByte();
	out.head = readLiteral(reader, out.variableCount);
	for (int i = 0; i < bodyCount && reader.ok; i++)
		out.body.push_back(readLiteral(reader, out.variableCount));
	return reader.ok;
}

// --- bindings + the `extensionOf` builtin --------------------------------------------------------
inline std::optional<ByteString> resolveTerm(Term const& term, Bindings const& bindings) {
	if (!term.isVariable)
		return term.constant;
	if (term.variableIndex < (int)bindings.size())
		return bindings[term.variableIndex];
	return std::optional<ByteString>();
}
// Extension after the last '.' of `path`; empty if none. Deterministic, pure.
inline ByteString extensionOf(ByteView path) {
	int dotIndex = -1;
	for (int i = 0; i < (int)path.size(); i++)
		if (path[i] == '.')
			dotIndex = i;
	if (dotIndex < 0 || dotIndex + 1 >= (int)path.size())
		return ByteString();
	return ByteString(path.substr((size_t)dotIndex + 1));
}

// The recursion-nesting bound for a query. Generous versus any REBAC group-nesting depth, and the
// terminating guard on a cyclic relation; fuel remains the secondary hard cap on total work.
inline constexpr int DEFAULT_DEPTH = 32;

// Forward decl for the mutually-recursive coroutines (Rule/Bindings by value: coroutine-frame safety).
template <class Txn>
typename Txn::template Result<Unit> continueBody(Txn& transaction,
                                                 Rule rule,
                                                 int literalIndex,
                                                 Bindings bindings,
                                                 std::vector<std::vector<ByteString>>& solutions,
                                                 int* fuelRemaining,
                                                 int depth);

// Evaluate one goal: expand matching rules (an IDB predicate) AND resolve stored facts (an EDB
// predicate), unioning both. A predicate may be both. `depth` bounds rule nesting; facts resolve at any
// depth. The caller folds duplicates. (Carve: RelEngine.cpp evaluateGoal, Txn&.)
template <class Txn>
typename Txn::template Result<Unit> evaluateGoal(Txn& transaction,
                                                 ByteView predicate,
                                                 std::vector<std::optional<ByteString>> const& argumentPattern,
                                                 std::vector<std::vector<ByteString>>& solutions,
                                                 int* fuelRemaining,
                                                 int depth) {
	if (*fuelRemaining <= 0)
		co_return Unit{};
	--*fuelRemaining;

	// Expand rules whose head predicate is `predicate` (range over ("rule", predicate, *)).
	if (depth > 0) {
		ByteString rangeBegin = encodeTuple({ ByteView("rule"), predicate });
		RangeResult rules = co_await transaction.getRange(rangeBegin, strinc(rangeBegin), 1000);
		for (KeyValue const& ruleRow : rules) {
			Rule rule;
			if (!deserializeRule(ruleRow.value, rule))
				continue;
			if (rule.head.arguments.size() != argumentPattern.size())
				continue;
			Bindings bindings(rule.variableCount);
			bool unified = true;
			for (int argument = 0; argument < (int)argumentPattern.size() && unified; argument++) {
				if (!argumentPattern[argument].has_value())
					continue; // output position: the head variable is filled by the body
				Term const& headArgument = rule.head.arguments[argument];
				if (headArgument.isVariable) {
					if (bindings[headArgument.variableIndex].has_value() &&
					    bindings[headArgument.variableIndex].value() != argumentPattern[argument].value())
						unified = false;
					else
						bindings[headArgument.variableIndex] = argumentPattern[argument];
				} else if (headArgument.constant != argumentPattern[argument].value()) {
					unified = false;
				}
			}
			if (unified)
				co_await continueBody(transaction, rule, 0, bindings, solutions, fuelRemaining, depth);
		}
	}

	// Also resolve `predicate` as a stored binary EDB relation, multi-valued and index-enumerable.
	if (argumentPattern.size() == 2) {
		bool firstBound = argumentPattern[0].has_value();
		bool secondBound = argumentPattern[1].has_value();
		if (firstBound && secondBound) {
			std::optional<ByteString> point = co_await transaction.get(
			    encodeTuple({ ByteView("edb"), predicate, argumentPattern[0].value(), argumentPattern[1].value() }));
			if (point.has_value())
				solutions.push_back({ argumentPattern[0].value(), argumentPattern[1].value() });
		} else if (firstBound) {
			ByteString prefix = encodeTuple({ ByteView("edb"), predicate, argumentPattern[0].value() });
			RangeResult facts = co_await transaction.getRange(prefix, strinc(prefix), 10000);
			for (KeyValue const& fact : facts)
				solutions.push_back({ argumentPattern[0].value(), decodeTrailingElement(fact.key, prefix) });
		} else if (secondBound) {
			ByteString prefix = encodeTuple({ ByteView("edbr"), predicate, argumentPattern[1].value() });
			RangeResult facts = co_await transaction.getRange(prefix, strinc(prefix), 10000);
			for (KeyValue const& fact : facts)
				solutions.push_back({ decodeTrailingElement(fact.key, prefix), argumentPattern[1].value() });
		}
	}
	co_return Unit{};
}

// Solve the rule body from `literalIndex` under `bindings`; on completion snapshot the head as a
// solution. (Carve: RelEngine.cpp continueBody, Txn&.)
template <class Txn>
typename Txn::template Result<Unit> continueBody(Txn& transaction,
                                                 Rule rule,
                                                 int literalIndex,
                                                 Bindings bindings,
                                                 std::vector<std::vector<ByteString>>& solutions,
                                                 int* fuelRemaining,
                                                 int depth) {
	if (*fuelRemaining <= 0)
		co_return Unit{};
	if (literalIndex == (int)rule.body.size()) {
		std::vector<ByteString> solution;
		for (Term const& headArgument : rule.head.arguments) {
			std::optional<ByteString> resolved = resolveTerm(headArgument, bindings);
			solution.push_back(resolved.has_value() ? resolved.value() : ByteString());
		}
		solutions.push_back(std::move(solution));
		co_return Unit{};
	}
	Literal const& literal = rule.body[literalIndex];

	// Builtin: extensionOf(Path, Extension) - Path must be bound; bind Extension, continue.
	if (literal.predicate == "ext_of" && literal.arguments.size() == 2) {
		std::optional<ByteString> path = resolveTerm(literal.arguments[0], bindings);
		if (!path.has_value())
			co_return Unit{};
		ByteString extension = extensionOf(path.value());
		Term const& output = literal.arguments[1];
		if (output.isVariable) {
			std::optional<ByteString> saved = bindings[output.variableIndex];
			bindings[output.variableIndex] = extension;
			co_await continueBody(transaction, rule, literalIndex + 1, bindings, solutions, fuelRemaining, depth);
			bindings[output.variableIndex] = saved;
		} else if (output.constant == extension) {
			co_await continueBody(transaction, rule, literalIndex + 1, bindings, solutions, fuelRemaining, depth);
		}
		co_return Unit{};
	}

	// Relation literal: build a sub-pattern from the resolved arguments, solve it, bind outputs, continue.
	std::vector<std::optional<ByteString>> subPattern;
	subPattern.reserve(literal.arguments.size());
	for (Term const& argument : literal.arguments)
		subPattern.push_back(resolveTerm(argument, bindings));
	std::vector<std::vector<ByteString>> subSolutions;
	co_await evaluateGoal(transaction, ByteView(literal.predicate), subPattern, subSolutions, fuelRemaining, depth - 1);
	for (std::vector<ByteString> const& subSolution : subSolutions) {
		if (subSolution.size() != literal.arguments.size())
			continue;
		Bindings extended = bindings;
		bool unified = true;
		for (int argument = 0; argument < (int)literal.arguments.size() && unified; argument++) {
			Term const& term = literal.arguments[argument];
			if (term.isVariable) {
				if (extended[term.variableIndex].has_value() &&
				    extended[term.variableIndex].value() != subSolution[argument])
					unified = false;
				else
					extended[term.variableIndex] = subSolution[argument];
			} else if (term.constant != subSolution[argument]) {
				unified = false;
			}
		}
		if (unified)
			co_await continueBody(transaction, rule, literalIndex + 1, extended, solutions, fuelRemaining, depth);
	}
	co_return Unit{};
}

} // namespace releng

// The public engine, generic over the NetphysTxn concept. Static entry points; stateless.
template <class Txn>
struct RelEngine {
	// Solve predicate(argumentPattern) over rules + facts. Appends full-argument solution tuples, as a
	// set: duplicates folded in a deterministic order-preserving pass (never a hash set - Unseed safety).
	// (Carve: RelEngine::query, Txn&.)
	static typename Txn::template Result<Unit> query(Txn& transaction,
	                                                 ByteView predicate,
	                                                 std::vector<std::optional<ByteString>> const& argumentPattern,
	                                                 std::vector<std::vector<ByteString>>& solutions,
	                                                 int fuel = 10000) {
		int fuelRemaining = fuel;
		std::vector<std::vector<ByteString>> raw;
		co_await releng::evaluateGoal(
		    transaction, predicate, argumentPattern, raw, &fuelRemaining, releng::DEFAULT_DEPTH);
		for (std::vector<ByteString> const& candidate : raw) {
			bool seen = false;
			for (std::vector<ByteString> const& kept : solutions) {
				if (kept == candidate) {
					seen = true;
					break;
				}
			}
			if (!seen)
				solutions.push_back(candidate);
		}
		co_return Unit{};
	}

	// The web_body-style ordered fold: concatenate, in key order, the values of every chunk under the
	// tuple prefix `prefixElements` (e.g. {"asset","mujoco-guest",<sha256>}). This is how the
	// content-addressed guest ELF is loaded as DATA out of the logical DB - one key-ordered getRange,
	// deterministic. The chunk index is the next tuple element (a fixed-width big-endian key), so the
	// lexicographic range order IS the chunk order.
	static typename Txn::template Result<Unit> foldChunks(Txn& transaction,
	                                                      std::vector<ByteView> prefixElements,
	                                                      std::vector<uint8_t>& out) {
		ByteString prefix = releng::encodeTuple(prefixElements);
		ByteString end = releng::strinc(prefix);
		ByteString cursor = prefix;
		for (;;) {
			RangeResult chunks = co_await transaction.getRange(cursor, end, 10000);
			if (chunks.empty())
				break;
			for (KeyValue const& chunk : chunks)
				out.insert(out.end(), chunk.value.begin(), chunk.value.end());
			// Continue past the last key read (exclusive) in case the blob exceeds one getRange batch.
			cursor = chunks.back().key;
			cursor.push_back('\x00');
		}
		co_return Unit{};
	}
};

} // namespace netphys

#endif // FDBSERVER_NETPHYS_RELENGINE_H
