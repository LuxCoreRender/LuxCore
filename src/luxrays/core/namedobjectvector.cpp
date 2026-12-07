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

#include <memory>
#include <sstream>
#include <algorithm>
#include <tuple>

#include <tbb/parallel_sort.h>

#include "luxrays/core/namedobject.h"
#include "luxrays/usings.h"
#include "luxrays/utils/strutils.h"
#include "luxrays/core/namedobjectvector.h"

using namespace std;
using namespace luxrays;

//------------------------------------------------------------------------------
// NamedObjectVector
//------------------------------------------------------------------------------


NamedObjectVector::NamedObjectVector() {
}

void NamedObjectVector::EnsureSorted(bool force) const {
	// Merge the pending tail into the sorted prefix when it grows past a
	// small constant threshold: the tail scan in lookups stays O(1024) and
	// each merge is O(n) (sort the small tail + inplace_merge), so n inserts
	// + n interleaved lookups cost O(n * 1024 + n^2/1024) — no quadratic
	// blowup. force=true (FinalizeBulk) does one full parallel_sort instead.
	if (nameSortedSize == nameIndex.size() && ptrSortedSize == ptrIndex.size())
		return;
	auto mergeName = [&] {
		if (force) {
			tbb::parallel_sort(nameIndex.begin(), nameIndex.end());
		} else {
			std::sort(nameIndex.begin() + nameSortedSize, nameIndex.end());
			std::inplace_merge(nameIndex.begin(), nameIndex.begin() + nameSortedSize, nameIndex.end());
		}
		nameSortedSize = nameIndex.size();
	};
	if (force || nameIndex.size() - nameSortedSize > 1024)
		mergeName();
	auto mergePtr = [&] {
		if (force) {
			tbb::parallel_sort(ptrIndex.begin(), ptrIndex.end());
		} else {
			std::sort(ptrIndex.begin() + ptrSortedSize, ptrIndex.end());
			std::inplace_merge(ptrIndex.begin(), ptrIndex.begin() + ptrSortedSize, ptrIndex.end());
		}
		ptrSortedSize = ptrIndex.size();
	};
	if (force || ptrIndex.size() - ptrSortedSize > 1024)
		mergePtr();
}

const u_int *NamedObjectVector::FindName(const std::string &name) const {
	EnsureSorted();
	const uint64_t h = HashName(name);
	// binary search in the sorted prefix
	auto lo = std::lower_bound(nameIndex.begin(), nameIndex.begin() + nameSortedSize, h,
		[](const auto &p, uint64_t v) { return p.first < v; });
	auto hi = std::upper_bound(nameIndex.begin(), nameIndex.begin() + nameSortedSize, h,
		[](uint64_t v, const auto &p) { return v < p.first; });
	for (auto it = lo; it != hi; ++it)
		if (objs[it->second]->GetName() == name)
			return &it->second;
	// linear scan of the pending tail
	for (size_t i = nameSortedSize; i < nameIndex.size(); ++i)
		if (nameIndex[i].first == h && objs[nameIndex[i].second]->GetName() == name)
			return &nameIndex[i].second;
	return nullptr;
}

const u_int *NamedObjectVector::FindPtr(const NamedObject *ptr) const {
	EnsureSorted();
	auto it = std::lower_bound(ptrIndex.begin(), ptrIndex.begin() + ptrSortedSize, ptr,
		[](const auto &p, const NamedObject *v) { return p.first < v; });
	if (it != ptrIndex.begin() + ptrSortedSize && it->first == ptr)
		return &it->second;
	for (size_t i = ptrSortedSize; i < ptrIndex.size(); ++i)
		if (ptrIndex[i].first == ptr)
			return &ptrIndex[i].second;
	return nullptr;
}

// Erase the ptrIndex entry for ptr (sorted prefix via binary search, pending
// tail via linear scan). Returns true if found.
static bool ErasePtrEntry(std::vector<std::pair<const NamedObject *, u_int>> &vec,
		size_t sortedSize, const NamedObject *ptr) {
	auto mid = vec.begin() + sortedSize;
	auto it = std::lower_bound(vec.begin(), mid, ptr,
		[](const auto &p, const NamedObject *v) { return p.first < v; });
	if (it != mid && it->first == ptr) {
		vec.erase(it);
		return true;
	}
	for (size_t i = sortedSize; i < vec.size(); ++i)
		if (vec[i].first == ptr) {
			vec.erase(vec.begin() + i);
			return true;
		}
	return false;
}

// Specialization (definition) of DefineObj for NamedObject
// Derived classes will rely on it
template<>
std::tuple< NamedObject&, std::unique_ptr<NamedObject> >
NamedObjectVector::DefineObj(std::unique_ptr<NamedObject>&& obj) {

	const std::string name = obj->GetName();

	if (const u_int *existing = FindName(name)) {
		// The object already exists in the container

		// Update name/object definition
		const u_int index = *existing;
		NamedObject *oldPtr = objs[index].get();
		std::swap(objs[index], obj);  // warning: obj now contains the old object

		// Get reference on new object in container
		auto& newObjRef = *objs[index];

		// Update index structures (name mapping is unchanged, only the
		// object pointer at this index changed). Replacement is rare, so an
		// erase + append is fine.
		ErasePtrEntry(ptrIndex, ptrSortedSize, oldPtr);
		ptrIndex.emplace_back(&newObjRef, index);

		// Return
		return std::make_tuple(std::ref(newObjRef), std::move(obj));

	} else {
		// The object does not already exist in the container: O(1) append;
		// the index vectors are merged/sorted lazily by EnsureSorted()
		const u_int index = objs.size();
		const uint64_t h = HashName(name);
		objs.push_back(std::move(obj));  // warning: obj is no more valid (moved...)

		auto& newObjRef = *objs.back();

		nameIndex.emplace_back(h, index);
		ptrIndex.emplace_back(&newObjRef, index);

		return std::make_tuple(std::ref(newObjRef), std::move(std::unique_ptr<NamedObject>()));
	}
}

u_int NamedObjectVector::DefineObjNew(const std::string &name, NamedObjectUPtr &&obj) {
	// Bulk-duplication insert: the caller guarantees the name is new and has
	// Reserve()d the container, so skip the duplicate check and just append
	// (hash, index) pairs; the vectors are merged by EnsureSorted()/FinalizeBulk()
	const u_int index = (u_int)objs.size();
	// Hash BEFORE moving obj: the caller may pass obj->GetName() as `name`,
	// which dangles once obj is moved
	const uint64_t h = HashName(name);
	objs.push_back(std::move(obj));
	nameIndex.emplace_back(h, index);
	ptrIndex.emplace_back(objs.back().get(), index);
	return index;
}


bool NamedObjectVector::IsObjDefined(const string &name) const {
	return FindName(name) != nullptr;
}

NamedObjectConstRef NamedObjectVector::GetObj(const string &name) const {
	return *objs[GetIndex(name)];
}

NamedObjectRef NamedObjectVector::GetObj(const string &name) {
	return *objs[GetIndex(name)];
}

NamedObjectConstRef NamedObjectVector::GetObj(const u_int index) const {
	return *objs[index];
}

NamedObjectRef NamedObjectVector::GetObj(const u_int index) {
	return *objs[index];
}

u_int NamedObjectVector::GetIndex(const string &name) const {
	if (const u_int *found = FindName(name))
		return *found;
	throw UndefinedNamedObjectError(
		"Reference to an undefined NamedObject name: " + name
	);
}

u_int NamedObjectVector::GetIndex(NamedObjectConstRef o) const {
	if (const u_int *found = FindPtr(&o))
		return *found;
	throw UndefinedNamedObjectError(
		"Reference to an undefined NamedObject pointer: " + luxrays::ToString(&o)
	);
}

const string &NamedObjectVector::GetName(const u_int index) const {
	if (index >= objs.size())
		throw UndefinedNamedObjectError(
			"Reference to an undefined NamedObject index: " + luxrays::ToString(index)
		);
	else
		return objs[index]->GetName();
}

const string &NamedObjectVector::GetName(NamedObjectConstRef o) const {
	// Throws if the object is not in the container
	GetIndex(o);
	return o.GetName();
}

u_int NamedObjectVector::GetSize()const {
	return static_cast<u_int>(objs.size());
}

//void NamedObjectVector::GetNames(std::vector<string> &names) const {
	//const u_int size = GetSize();
	//names.resize(size);

	//for (u_int i = 0; i < size; ++i)
		//names[i] = GetName(i);
//}

template<>
NamedObjectUPtr NamedObjectVector::DeleteObj<NamedObject>(const string &name) {
	// We swap remove target and last object, and pop back
	if (objs.empty()) throw("Trying to delete an object in an empty container");

	// Record index
	auto removeObjIndex = GetIndex(name);
	auto lastObjIndex = objs.size() - 1;

	NamedObject *removedPtr = objs[removeObjIndex].get();

	// Erase the removed object's entries. Deletion is rare, so plain linear
	// scans are fine; afterwards force a lazy re-sort (sorted sizes to 0)
	// to avoid any prefix-boundary bookkeeping bugs.
	for (size_t i = 0; i < nameIndex.size(); ++i)
		if (nameIndex[i].second == removeObjIndex) {
			nameIndex.erase(nameIndex.begin() + i);
			break;
		}
	ErasePtrEntry(ptrIndex, ptrIndex.size(), removedPtr);  // whole vector

	if (lastObjIndex != removeObjIndex)
	{
		std::swap(objs[removeObjIndex], objs[lastObjIndex]);

		// the last object moved to removeObjIndex: update its index entries
		for (auto &e : nameIndex)
			if (e.second == lastObjIndex)
				e.second = removeObjIndex;
		for (auto &e : ptrIndex)
			if (e.second == lastObjIndex)
				e.second = removeObjIndex;
	}

	// remove last
	NamedObjectUPtr ret = std::move(objs.back());
	objs.pop_back();
	nameSortedSize = 0;
	ptrSortedSize = 0;
	return std::move(ret);
}


void NamedObjectVector::DeleteObjs(const std::vector<string> &names) {

	for (const string& name : names) {
		DeleteObj<NamedObject>(name);
	}
}


std::ostream& operator<<(std::ostream& os, const luxrays::NamedObject& obj) {
    os << obj.GetName(); // Print the NamedObject
    return os;
}

template<typename T>
std::ostream& operator<<(std::ostream& os, const std::reference_wrapper<T>& ref) {
    os << ref.get(); // Print the value the wrapper refers to
    return os;
}

template<class VecType> void PrintVec(const VecType &vec, ostream &os) {
	os << "Vec[";
	os << "(";
	for (auto i = vec.begin(), iend = vec.end(); i != iend; ++i) {
		if (i != vec.begin())
			os << ", ";
		os << "(" << i->first << ", " << i->second << ")";
	}
	os << ")";
	os << "]";
}

string NamedObjectVector::ToString() const {
	stringstream ss;

	ss << "NamedObjectVector[\n";

	for (u_int i = 0; i < objs.size(); ++i) {
		if (i > 0)
			ss << ", ";
		ss << "(" << i << ", " << &objs[i] << ")";
	}
	ss << ",\n";

	ss << "nameIndex[";
	PrintVec(nameIndex, ss);
	ss << "],\n";

	ss << "ptrIndex[";
	PrintVec(ptrIndex, ss);
	ss << "]\n";

	ss << "]";

	return ss.str();
}
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4
