/*
 * StoreCatalog.h — rows and the catalog of the relational store v1 (flow-free).
 *
 * A port of domain/spec/Hidama/RelationalStore.lean in V-Sekai-fire/hidama-fdb. A row is one FDB key
 * and value, both StoreTuple.h tuples: key (space, relation, key columns...), value (version, value
 * columns...). Every layout but the hardcoded meta-schema (relation 0, version 0) is a `schema` row, so
 * a new or changed relation is a data commit, never a rebuild.
 *
 * A Catalog is an immutable value: adding a `schema` row returns a new catalog and leaves the old one
 * whole, so a reader can keep decoding against one catalog while the next is built beside it.
 */
#ifndef FDBSERVER_NETPHYS_STORECATALOG_H
#define FDBSERVER_NETPHYS_STORECATALOG_H
#pragma once

#include "fdbserver/netphys/StoreTuple.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace netphys {
namespace store {

struct Column {
	std::vector<uint8_t> name; // UTF-8
	TypeFamily family = TypeFamily::Bytes;

	bool operator==(const Column& p_other) const { return name == p_other.name && family == p_other.family; }
};

struct Layout {
	std::vector<uint8_t> name; // UTF-8
	std::vector<Column> keyColumns;
	std::vector<Column> valueColumns;
};

struct Row {
	uint64_t space = 0;
	StoreInteger relation = 0;
	uint64_t version = 0;
	std::vector<Element> key;
	std::vector<Element> value;
};

struct Entry {
	uint64_t space = 0;
	StoreInteger relation = 0;
	uint64_t version = 0;
	Layout layout;
};

inline constexpr StoreInteger SCHEMA_RELATION = 0;

inline std::vector<uint8_t> utf8Of(const char* p_text) {
	std::string text(p_text);
	return std::vector<uint8_t>(text.begin(), text.end());
}

// Later versions of `schema` only append value columns, so every version's rows start with these three.
inline const Layout& metaSchema() {
	static const Layout layout{ utf8Of("schema"),
		                        { { utf8Of("relation"), TypeFamily::Integer },
		                          { utf8Of("version"), TypeFamily::Integer } },
		                        { { utf8Of("name"), TypeFamily::String },
		                          { utf8Of("key_columns"), TypeFamily::Nested },
		                          { utf8Of("value_columns"), TypeFamily::Nested } } };
	return layout;
}

// A pinned relation (negative id) and `schema` itself are catalogued in space 0 for every space.
inline uint64_t catalogSpace(uint64_t p_space, StoreInteger p_relation) {
	return p_relation <= 0 ? 0 : p_space;
}

// A column's family is stored as its familyCode; only those six numbers name a family.
inline std::optional<TypeFamily> familyOfNumber(StoreInteger p_number) {
	for (TypeFamily family : { TypeFamily::Bytes,
	                           TypeFamily::String,
	                           TypeFamily::Nested,
	                           TypeFamily::Integer,
	                           TypeFamily::Double,
	                           TypeFamily::Boolean }) {
		if ((StoreInteger)familyCode(family) == p_number) {
			return family;
		}
	}
	return std::nullopt;
}

inline Element columnElement(const Column& p_column) {
	return Element::makeNested(
	    { Element::makeString(p_column.name), Element::makeInteger((StoreInteger)familyCode(p_column.family)) });
}

inline std::optional<Column> columnOfElement(const Element& p_element) {
	if (p_element.family != TypeFamily::Nested || p_element.nested.size() != 2 ||
	    p_element.nested[0].family != TypeFamily::String || p_element.nested[1].family != TypeFamily::Integer) {
		return std::nullopt;
	}
	std::optional<TypeFamily> family = familyOfNumber(p_element.nested[1].integer);
	if (!family.has_value()) {
		return std::nullopt;
	}
	return Column{ p_element.nested[0].bytes, family.value() };
}

inline std::optional<std::vector<Column>> columnsOfElements(const std::vector<Element>& p_elements) {
	std::vector<Column> columns;
	columns.reserve(p_elements.size());
	for (const Element& element : p_elements) {
		std::optional<Column> column = columnOfElement(element);
		if (!column.has_value()) {
			return std::nullopt;
		}
		columns.push_back(std::move(column.value()));
	}
	return columns;
}

inline std::vector<Element> layoutValues(const Layout& p_layout) {
	std::vector<Element> keyColumns;
	keyColumns.reserve(p_layout.keyColumns.size());
	for (const Column& column : p_layout.keyColumns) {
		keyColumns.push_back(columnElement(column));
	}
	std::vector<Element> valueColumns;
	valueColumns.reserve(p_layout.valueColumns.size());
	for (const Column& column : p_layout.valueColumns) {
		valueColumns.push_back(columnElement(column));
	}
	return { Element::makeString(p_layout.name),
		     Element::makeNested(std::move(keyColumns)),
		     Element::makeNested(std::move(valueColumns)) };
}

// Reads the three columns every version of `schema` starts with; a later version's extra columns are
// not part of the layout.
inline std::optional<Layout> layoutOfValues(const std::vector<Element>& p_values) {
	if (p_values.size() < 3 || p_values[0].family != TypeFamily::String || p_values[1].family != TypeFamily::Nested ||
	    p_values[2].family != TypeFamily::Nested) {
		return std::nullopt;
	}
	std::optional<std::vector<Column>> keyColumns = columnsOfElements(p_values[1].nested);
	std::optional<std::vector<Column>> valueColumns = columnsOfElements(p_values[2].nested);
	if (!keyColumns.has_value() || !valueColumns.has_value()) {
		return std::nullopt;
	}
	return Layout{ p_values[0].bytes, std::move(keyColumns.value()), std::move(valueColumns.value()) };
}

inline bool conforms(const std::vector<Column>& p_columns, const std::vector<Element>& p_elements) {
	if (p_columns.size() != p_elements.size()) {
		return false;
	}
	for (size_t index = 0; index < p_columns.size(); index++) {
		if (p_columns[index].family != p_elements[index].family) {
			return false;
		}
	}
	return true;
}

class Catalog {
public:
	const Layout* lookup(uint64_t p_space, StoreInteger p_relation, uint64_t p_version) const {
		if (p_relation == SCHEMA_RELATION && p_version == 0) {
			return &metaSchema();
		}
		EntryKey key(catalogSpace(p_space, p_relation), p_relation, p_version);
		auto found = layouts.find(key);
		return found == layouts.end() ? nullptr : &found->second;
	}

	// The catalog with the entry added, or nothing when the entry would make a version ambiguous, change
	// a relation's key columns, catalog a pinned layout outside space 0, or drop a root column of `schema`.
	std::optional<Catalog> add(const Entry& p_entry) const {
		if (p_entry.space != catalogSpace(p_entry.space, p_entry.relation) ||
		    lookup(p_entry.space, p_entry.relation, p_entry.version) != nullptr) {
			return std::nullopt;
		}
		if (p_entry.relation == SCHEMA_RELATION && !extendsMetaSchema(p_entry.layout)) {
			return std::nullopt;
		}
		for (const std::pair<const EntryKey, Layout>& sibling : layouts) {
			if (std::get<0>(sibling.first) == p_entry.space && std::get<1>(sibling.first) == p_entry.relation &&
			    sibling.second.keyColumns != p_entry.layout.keyColumns) {
				return std::nullopt;
			}
		}
		Catalog next = *this;
		next.layouts.emplace(EntryKey(p_entry.space, p_entry.relation, p_entry.version), p_entry.layout);
		return next;
	}

private:
	using EntryKey = std::tuple<uint64_t, StoreInteger, uint64_t>; // (catalog space, relation, version)

	static bool extendsMetaSchema(const Layout& p_layout) {
		const Layout& root = metaSchema();
		if (p_layout.keyColumns != root.keyColumns || p_layout.valueColumns.size() < root.valueColumns.size()) {
			return false;
		}
		for (size_t index = 0; index < root.valueColumns.size(); index++) {
			if (!(p_layout.valueColumns[index] == root.valueColumns[index])) {
				return false;
			}
		}
		return true;
	}

	std::map<EntryKey, Layout> layouts;
};

inline std::optional<Row> decodeRow(const Catalog& p_catalog,
                                    const std::vector<uint8_t>& p_key,
                                    const std::vector<uint8_t>& p_value) {
	std::optional<std::vector<Element>> key = unpack(p_key);
	std::optional<std::vector<Element>> value = unpack(p_value);
	if (!key.has_value() || !value.has_value() || key->size() < 2 || value->empty() ||
	    (*key)[0].family != TypeFamily::Integer || (*key)[1].family != TypeFamily::Integer ||
	    (*value)[0].family != TypeFamily::Integer || (*key)[0].integer < 0 || (*value)[0].integer < 0) {
		return std::nullopt;
	}
	Row row;
	row.space = (uint64_t)(*key)[0].integer;
	row.relation = (*key)[1].integer;
	row.version = (uint64_t)(*value)[0].integer;
	row.key.assign(key->begin() + 2, key->end());
	row.value.assign(value->begin() + 1, value->end());
	const Layout* layout = p_catalog.lookup(row.space, row.relation, row.version);
	if (layout == nullptr || !conforms(layout->keyColumns, row.key) || !conforms(layout->valueColumns, row.value)) {
		return std::nullopt;
	}
	return row;
}

inline std::optional<Entry> entryOfRow(const Row& p_row) {
	if (p_row.relation != SCHEMA_RELATION || p_row.key.size() != 2 || p_row.key[0].family != TypeFamily::Integer ||
	    p_row.key[1].family != TypeFamily::Integer || p_row.key[1].integer < 0) {
		return std::nullopt;
	}
	std::optional<Layout> layout = layoutOfValues(p_row.value);
	if (!layout.has_value()) {
		return std::nullopt;
	}
	return Entry{ p_row.space, p_row.key[0].integer, (uint64_t)p_row.key[1].integer, std::move(layout.value()) };
}

// One `schema` row joins the catalog: it decodes under the catalog so far, reads as an entry, and adds.
inline std::optional<Catalog> addSchemaRow(const Catalog& p_catalog,
                                           const std::vector<uint8_t>& p_key,
                                           const std::vector<uint8_t>& p_value) {
	std::optional<Row> row = decodeRow(p_catalog, p_key, p_value);
	if (!row.has_value()) {
		return std::nullopt;
	}
	std::optional<Entry> entry = entryOfRow(row.value());
	if (!entry.has_value()) {
		return std::nullopt;
	}
	return p_catalog.add(entry.value());
}

inline std::string rowKey(const Row& p_row) {
	std::vector<Element> elements{ Element::makeInteger((StoreInteger)p_row.space),
		                           Element::makeInteger(p_row.relation) };
	elements.insert(elements.end(), p_row.key.begin(), p_row.key.end());
	return packElements(elements);
}

inline std::string rowValue(const Row& p_row) {
	std::vector<Element> elements{ Element::makeInteger((StoreInteger)p_row.version) };
	elements.insert(elements.end(), p_row.value.begin(), p_row.value.end());
	return packElements(elements);
}

} // namespace store
} // namespace netphys

#endif
