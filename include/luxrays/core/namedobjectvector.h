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

#include <tsl/robin_map.h>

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
	/// check (the caller guarantees the name is new), the name is moved into
	/// the name map instead of being copied twice. The caller must Reserve()
	/// beforehand. Returns the index of the inserted object.
	u_int DefineObjNew(std::string &&name, NamedObjectUPtr &&obj);

	/// Variant of DefineObjNew that skips the name map entirely (for bulk
	/// entries that are never looked up by name, e.g. instance meshes: the
	/// object keeps its name via SetName, so GetName(index) still works).
	/// Only objs + ptr2index are updated. Returns the index of the object.
	u_int DefineObjNewNoName(NamedObjectUPtr &&obj);

	/// Index-based removal (swap-with-back; fixes up both index maps).
	/// Needed for bulk entries not present in name2index.
	std::unique_ptr<NamedObject> DeleteObj(const u_int index);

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

	/// Reserve space for n objects (object vector + both index maps), so that
	/// bulk insertions (e.g. object duplication batches) don't rehash while
	/// growing to millions of entries. No-op when n is not above the
	/// previously reserved capacity (tsl::robin_map::reserve() rehashes
	/// unconditionally, so calling it on every batch would be quadratic)
	void Reserve(const size_t n) {
		// Round up with headroom: tsl::robin_map::reserve() rehashes
		// unconditionally, so repeated small increments would be quadratic
		const size_t target = (n * 5) / 4 + 16;
		if (target <= reservedCapacity)
			return;
		reservedCapacity = target;
		objs.reserve(target);
		name2index.reserve(target);
		ptr2index.reserve(target);
	}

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

	// Flat hash maps replacing the former boost::bimaps: one hash per
	// lookup/insert instead of multi_index node machinery (this container
	// can hold millions of entries when duplicating object instances)
	tsl::robin_map<std::string, u_int> name2index;
	tsl::robin_map<const NamedObject *, u_int> ptr2index;
	size_t reservedCapacity = 0;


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
