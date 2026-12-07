/***************************************************************************
 * Copyright 1998-2026 by authors (see AUTHORS.txt)                        *
 *                                                                         *
 *   This file is part of LuxCoreRender.                                   *
 *                                                                         *
 * Licensed under the Apache License, Version 2.0 (the "License");         *
 * you may not use this file except in compliance with the License.        *
 * You may obtain a copy of the License at                                 *
 *                                                                         *
 *     http://www.apache.org/licenses/LICENSE-2.0                          *
 *                                                                         *
 * Unless required by applicable law or agreed to in writing, software     *
 * distributed under the License is distributed on an "AS IS" BASIS,       *
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.*
 * See the License for the specific language governing permissions and     *
 * limitations under the License.                                          *
 ***************************************************************************/

#ifndef _LUXRAYS_NAMEDOBJECTVECTOR_H
#define	_LUXRAYS_NAMEDOBJECTVECTOR_H

#include <memory>
#include <string>
#include <vector>
#include <ostream>
#include <ranges>
#include <cstdint>

#include "luxrays/luxrays.h"
#include "luxrays/usings.h"
#include "luxrays/core/namedobject.h"

namespace slg {
	class ExtMeshCache;
}

namespace luxrays {

struct UndefinedNamedObjectError : public std::runtime_error {
	UndefinedNamedObjectError(const std::string& msg) : std::runtime_error(msg) {}
};




class NamedObjectVector {
public:
	NamedObjectVector();
	virtual ~NamedObjectVector() = default;

	/// DefineObj allows to transfer the given named object to the object container.
	/// The container takes ownership of the transfered object.
	///
	/// If an object with the same name already exists in the container, it is
	/// swapped with the new transfered object and returned to caller
	///
	/// Return: a tuple containing:
	/// - a reference to the transfered object, now in the container,
	/// - and the old object (as a std::unique_ptr), if there was one,
	///	  or nullptr in other cases
	///
	///	See also specialization for NamedObject
	template<typename T>
	std::tuple< T&, std::unique_ptr<T> > DefineObj(std::unique_ptr<T>&& obj) {
		// Run base class method
		auto [newObjRef, oldObjPtr] = DefineObj<NamedObject>(std::move(obj));

		// Cast result to derived and return
		auto& newDerivedRef = dynamic_cast<T&>(newObjRef);
		auto oldDerivedPtr = oldObjPtr ?
			dynamic_uptr_cast<T>(std::move(oldObjPtr)) :
			std::unique_ptr<T>();

		return std::make_tuple(std::ref(newDerivedRef), std::move(oldDerivedPtr));
	}

	/// Batch-insert variant of DefineObj for bulk duplication: no duplicate
	/// check (the caller guarantees the name is new); appends (hash, index)
	/// pairs to the index vectors, which are sorted once by FinalizeBulk().
	/// The caller must Reserve() beforehand. Returns the index of the
	/// inserted object.
	u_int DefineObjNew(const std::string &name, NamedObjectUPtr &&obj);

	/// Delete a named object from the container.
	///
	/// Please note that the name object is just removed, not
	/// destroyed. The object holder (unique_ptr) is returned
	/// to caller for further finalization
	template<typename T>
	std::unique_ptr<T> DeleteObj(const std::string &name);

	// Workaround for gcc bug 85282 (https://gcc.gnu.org/bugzilla/show_bug.cgi?id=85282)
#ifndef __GNUG__
	template<>  // Specialization for NamedObject; other types will rely on it
	std::unique_ptr<NamedObject> DeleteObj<NamedObject>(const std::string &name);
#endif

	void DeleteObjs(const std::vector<std::string> &names);

	bool IsObjDefined(const std::string &name) const;

	NamedObjectConstRef GetObj(const std::string &name) const;
	NamedObjectRef GetObj(const std::string &name);
	NamedObjectConstRef GetObj(const u_int index) const;
	NamedObjectRef GetObj(const u_int index);

	u_int GetIndex(const std::string &name) const;
	u_int GetIndex(NamedObjectConstRef o) const;

	const std::string &GetName(const u_int index) const;
	const std::string &GetName(NamedObjectConstRef o) const;

	u_int GetSize()const;

	/// Reserve space for n objects (object vector + both index vectors), so
	/// that bulk insertions (e.g. object duplication batches) don't reallocate
	/// while growing to millions of entries. No-op when n is not above the
	/// previously reserved capacity (repeated small increments would be
	/// quadratic through reallocation)
	void Reserve(const size_t n) {
		// Round up with headroom
		const size_t target = (n * 5) / 4 + 16;
		if (target <= reservedCapacity)
			return;
		reservedCapacity = target;
		objs.reserve(target);
		nameIndex.reserve(target);
		ptrIndex.reserve(target);
	}

	/// Fully sort the index vectors after a bulk run of DefineObjNew appends.
	/// Called once per batch by the bulk-insert callers; lookups also call
	/// EnsureSorted() lazily (threshold-based merge), so this is just an
	/// optimization to sort once in parallel instead of on first lookup.
	void FinalizeBulk() const { EnsureSorted(true); }

	auto ViewNames() const {
		// Returns a view of references to the object names
		return objs | std::views::transform([](const auto& obj) -> const std::string & {
			return obj->GetName();
		});
	}
	auto GetNames() const {
		auto view = ViewNames();
		return std::vector<std::string>(view.begin(), view.end());
	}
	auto ViewObjs() {
		// Returns a view of references to the objects
		return objs | std::views::transform([](const auto& obj) -> NamedObjectRef {
			return *obj;
		});
	}
	auto GetObjs() {
		auto view = ViewObjs();
		return std::vector<std::reference_wrapper<NamedObject>>(view.begin(), view.end());
	}


	std::string ToString() const;

private:
	friend class slg::ExtMeshCache;

	// Declaration order matters for construction/destruction!
	// Please do not modify
	std::vector<NamedObjectUPtr> objs;

	// Index structures as sorted vectors of (key, index), replacing the
	// former boost::bimaps and then the robin_maps: bulk insertions append
	// (key, index) pairs and sort once (tbb::parallel_sort), lookups binary-
	// search. The name string stays owned by the object itself; the name
	// index stores only its 64-bit hash (collisions verified against
	// objs[index]->GetName()). 8 bytes per entry, no per-node allocation,
	// no rehash — this container can hold millions of entries when
	// duplicating object instances.
	// Index vectors: [0, sortedSize) is kept sorted (by hash / by pointer),
	// the tail [sortedSize, end) holds pending appends. Inserts are O(1)
	// appends; EnsureSorted() merges the tail once it grows past a threshold
	// (amortized O(log n) per insert, like dynamic-array growth), so bulk
	// batches pay one parallel_sort and single inserts stay cheap.
	mutable std::vector<std::pair<uint64_t, u_int>> nameIndex;
	mutable std::vector<std::pair<const NamedObject *, u_int>> ptrIndex;
	mutable size_t nameSortedSize = 0;
	mutable size_t ptrSortedSize = 0;
	size_t reservedCapacity = 0;

	static uint64_t HashName(const std::string &name) {
		return std::hash<std::string>{}(name);
	}
	// Merge the pending tails into the sorted prefixes when they grow past a
	// threshold (amortized O(log n) per insert)
	void EnsureSorted(bool force = false) const;
	// Lookup helpers: binary search in the sorted prefix + linear scan of the
	// pending tail
	const u_int *FindName(const std::string &name) const;
	const u_int *FindPtr(const NamedObject *ptr) const;

};


// Specialization (declaration) of DefineObj for NamedObject class, so that
// derived classes can rely on it
template<>
std::tuple< NamedObject&, std::unique_ptr<NamedObject> >
NamedObjectVector::DefineObj(std::unique_ptr<NamedObject>&& obj);


// Workaround for gcc bug 85282 (https://gcc.gnu.org/bugzilla/show_bug.cgi?id=85282)
#ifdef __GNUG__
template<>  // Specialization for NamedObject; other types will rely on it
std::unique_ptr<NamedObject>
NamedObjectVector::DeleteObj<NamedObject>(const std::string &name);
#endif

// Out-of-class definition for DeleteObj
template<typename T>
std::unique_ptr<T> NamedObjectVector::DeleteObj(const std::string &name) {
	auto oldObjPtr = DeleteObj<NamedObject>(name);
	auto oldDerivedPtr = oldObjPtr ?
		dynamic_uptr_cast<T>(std::move(oldObjPtr)) :
		std::unique_ptr<T>();
	return std::move(oldDerivedPtr);
}


}  // Namespace luxrays

#endif	/* _LUXRAYS_NAMEDOBJECTVECTOR_H */
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4
