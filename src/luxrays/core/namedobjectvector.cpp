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
#include <limits>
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

// Caller must hold indexMtx (unique lock): merging mutates the index vectors.
void NamedObjectVector::EnsureSorted(bool force) const {
	if (force) {
		// Bulk finalization: one full parallel sort of each vector
		if (nameIndex.size() > nameSortedSize) {
			tbb::parallel_sort(nameIndex.begin(), nameIndex.end());
			nameSortedSize = nameIndex.size();
			pendingName.clear();
		}
		if (ptrIndex.size() > ptrSortedSize) {
			tbb::parallel_sort(ptrIndex.begin(), ptrIndex.end());
			ptrSortedSize = ptrIndex.size();
			pendingPtr.clear();
		}
	} else {
		MergeIfNeededUnlocked();
	}
}

void NamedObjectVector::MergeIfNeededUnlocked() const {
	// Merge a pending tail into its sorted prefix once the tail reaches
	// max(1024, sortedSize): the prefix then at least doubles, so the total
	// merge cost over n appends is O(n) (geometric series) and lookups stay
	// O(log n) (prefix binary search) + O(1) (pending map) — no quadratic
	// behavior when appends and lookups interleave (e.g. during Scene.Parse).
	if (nameIndex.size() - nameSortedSize >= std::max<size_t>(1024, nameSortedSize)) {
		std::sort(nameIndex.begin() + nameSortedSize, nameIndex.end());
		std::inplace_merge(nameIndex.begin(), nameIndex.begin() + nameSortedSize, nameIndex.end());
		nameSortedSize = nameIndex.size();
		pendingName.clear();
	}
	if (ptrIndex.size() - ptrSortedSize >= std::max<size_t>(1024, ptrSortedSize)) {
		std::sort(ptrIndex.begin() + ptrSortedSize, ptrIndex.end());
		std::inplace_merge(ptrIndex.begin(), ptrIndex.begin() + ptrSortedSize, ptrIndex.end());
		ptrSortedSize = ptrIndex.size();
		pendingPtr.clear();
	}
}

// No locking inside: the public FindName/FindPtr wrap these in a shared lock;
// writers call them with the unique lock already held.
const u_int *NamedObjectVector::FindNameUnlocked(const std::string &name) const {
	const uint64_t h = HashName(name);
	// binary search in the sorted prefix
	auto lo = std::lower_bound(nameIndex.begin(), nameIndex.begin() + nameSortedSize, h,
		[](const auto &p, uint64_t v) { return p.first < v; });
	auto hi = std::upper_bound(nameIndex.begin(), nameIndex.begin() + nameSortedSize, h,
		[](uint64_t v, const auto &p) { return v < p.first; });
	for (auto it = lo; it != hi; ++it)
		if (objs[it->second]->GetName() == name)
			return &it->second;
	// O(1) lookup in the pending map (the stored hash is verified against
	// the actual name, so 64-bit hash collisions are detected)
	auto pit = pendingName.find(h);
	if (pit != pendingName.end() && objs[pit->second]->GetName() == name)
		return &pit->second;
	// Fallback: linear scan of the tail entries not covered by the pending
	// map (bulk appends via DefineObjNew don't populate it). Skipped entirely
	// when the map covers the whole tail (single-define path).
	if (pendingName.size() != nameIndex.size() - nameSortedSize)
		for (size_t i = nameSortedSize; i < nameIndex.size(); ++i)
			if (nameIndex[i].first == h && objs[nameIndex[i].second]->GetName() == name)
				return &nameIndex[i].second;
	return nullptr;
}

const u_int *NamedObjectVector::FindPtrUnlocked(const NamedObject *ptr) const {
	auto it = std::lower_bound(ptrIndex.begin(), ptrIndex.begin() + ptrSortedSize, ptr,
		[](const auto &p, const NamedObject *v) { return p.first < v; });
	if (it != ptrIndex.begin() + ptrSortedSize && it->first == ptr)
		return &it->second;
	auto pit = pendingPtr.find(ptr);
	if (pit != pendingPtr.end())
		return &pit->second;
	if (pendingPtr.size() != ptrIndex.size() - ptrSortedSize)
		for (size_t i = ptrSortedSize; i < ptrIndex.size(); ++i)
			if (ptrIndex[i].first == ptr)
				return &ptrIndex[i].second;
	return nullptr;
}

// Caller must hold indexMtx (unique lock).
bool NamedObjectVector::ErasePtrEntryUnlocked(const NamedObject *ptr) {
	// pending tail first: O(1) via the map, then erase the vector tail entry
	auto pit = pendingPtr.find(ptr);
	if (pit != pendingPtr.end()) {
		for (size_t i = ptrSortedSize; i < ptrIndex.size(); ++i)
			if (ptrIndex[i].first == ptr) {
				ptrIndex.erase(ptrIndex.begin() + i);
				break;
			}
		pendingPtr.erase(pit);
		return true;
	}
	// sorted prefix: binary search + erase
	auto mid = ptrIndex.begin() + ptrSortedSize;
	auto it = std::lower_bound(ptrIndex.begin(), mid, ptr,
		[](const auto &p, const NamedObject *v) { return p.first < v; });
	if (it != mid && it->first == ptr) {
		ptrIndex.erase(it);
		// The sorted prefix is one entry shorter now
		--ptrSortedSize;
		return true;
	}
	return false;
}

// Specialization (definition) of DefineObj for NamedObject
// Derived classes will rely on it
template<>
std::tuple< NamedObject&, std::unique_ptr<NamedObject> >
NamedObjectVector::DefineObj(std::unique_ptr<NamedObject>&& obj) {
	std::unique_lock lock(indexMtx);

	const std::string name = obj->GetName();

	if (const u_int *existing = FindNameUnlocked(name)) {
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
		ErasePtrEntryUnlocked(oldPtr);
		ptrIndex.emplace_back(&newObjRef, index);
		pendingPtr.emplace(&newObjRef, index);

		// Return
		return std::make_tuple(std::ref(newObjRef), std::move(obj));

	} else {
		// The object does not already exist in the container: O(1) append to
		// the vectors + pending maps; the tail is merged lazily by
		// MergeIfNeededUnlocked() (geometric threshold, O(n) total merge cost)
		const u_int index = objs.size();
		const uint64_t h = HashName(name);
		objs.push_back(std::move(obj));  // warning: obj is no more valid (moved...)

		auto& newObjRef = *objs.back();

		nameIndex.emplace_back(h, index);
		ptrIndex.emplace_back(&newObjRef, index);
		pendingName.emplace(h, index);
		pendingPtr.emplace(&newObjRef, index);
		MergeIfNeededUnlocked();

		return std::make_tuple(std::ref(newObjRef), std::move(std::unique_ptr<NamedObject>()));
	}
}

u_int NamedObjectVector::DefineObjNew(const std::string &name, NamedObjectUPtr &&obj) {
	// Bulk-duplication insert: the caller guarantees the name is new and has
	// Reserve()d the container, and finalizes with FinalizeBulk() before any
	// by-name lookup, so this is a pure O(1) vector append — no duplicate
	// check, no pending-map insert, no merge (a lookup during the batch would
	// still find the entry: FindNameUnlocked falls back to a tail scan when
	// the pending map doesn't cover the whole tail, and it takes the shared
	// lock so it can never observe a half-appended state).
	std::unique_lock lock(indexMtx);
	const u_int index = (u_int)objs.size();
	// Hash BEFORE moving obj: the caller may pass obj->GetName() as `name`,
	// which dangles once obj is moved
	const uint64_t h = HashName(name);
	objs.push_back(std::move(obj));
	nameIndex.emplace_back(h, index);
	ptrIndex.emplace_back(objs.back().get(), index);
	return index;
}


u_int NamedObjectVector::DefineObjNewHashed(const uint64_t h, const std::string &name, NamedObjectUPtr &&obj) {
	// Same as DefineObjNew, but the name hash was precomputed by the caller
	std::unique_lock lock(indexMtx);
	const u_int index = (u_int)objs.size();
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
	std::shared_lock lock(indexMtx);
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
	std::shared_lock lock(indexMtx);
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
	std::unique_lock lock(indexMtx);
	// We swap remove target and last object, and pop back
	if (objs.empty()) throw("Trying to delete an object in an empty container");

	// Record index
	const u_int removeObjIndex = *FindNameUnlocked(name);
	const u_int lastObjIndex = objs.size() - 1;

	// Find the entry of an object in an index vector: binary search in the
	// sorted prefix, then scan the pending tail
	auto findEntry = [](auto &index, const size_t sortedSize, const auto &key, const u_int objIndex) {
		const auto mid = index.begin() + sortedSize;
		auto it = std::lower_bound(index.begin(), mid, key,
			[](const auto &p, const auto &v) { return p.first < v; });
		for (; it != mid && it->first == key; ++it)
			if (it->second == objIndex)
				return it;
		return std::find(mid, index.end(), std::make_pair(key, objIndex));
	};

	// Erase the entry of the removed object and, if the last object takes its
	// place, update the entry of the last object. The order of the keys doesn't
	// change, so the sorted prefix stays sorted.
	auto updateIndex = [&](auto &index, size_t &sortedSize, auto &pending,
			const auto &removeKey, const auto &lastKey) {
		const auto removeIt = findEntry(index, sortedSize, removeKey, removeObjIndex);
		if (removeIt < index.begin() + sortedSize)
			--sortedSize;
		index.erase(removeIt);

		const auto pendingIt = pending.find(removeKey);
		if (pendingIt != pending.end() && pendingIt->second == removeObjIndex)
			pending.erase(pendingIt);

		if (lastObjIndex != removeObjIndex) {
			findEntry(index, sortedSize, lastKey, lastObjIndex)->second = removeObjIndex;

			const auto pendingLastIt = pending.find(lastKey);
			if (pendingLastIt != pending.end() && pendingLastIt->second == lastObjIndex)
				pendingLastIt.value() = removeObjIndex;
		}
	};

	const NamedObject *removePtr = objs[removeObjIndex].get();
	const NamedObject *lastPtr = objs[lastObjIndex].get();
	updateIndex(nameIndex, nameSortedSize, pendingName, HashName(name), HashName(lastPtr->GetName()));
	updateIndex(ptrIndex, ptrSortedSize, pendingPtr, removePtr, lastPtr);

	// remove last
	std::swap(objs[removeObjIndex], objs[lastObjIndex]);
	NamedObjectUPtr ret = std::move(objs.back());
	objs.pop_back();
	return ret;
}


void NamedObjectVector::DeleteObjs(const std::vector<string> &names) {
	// Declared before the lock: the objects are destroyed after it is released
	std::vector<NamedObjectUPtr> removedObjs;
	std::unique_lock lock(indexMtx);

	// Mark the objects to remove. Undefined and duplicated names are ignored.
	constexpr u_int removed = std::numeric_limits<u_int>::max();
	std::vector<u_int> newIndices(objs.size(), 0);
	for (const string& name : names) {
		if (const u_int *index = FindNameUnlocked(name))
			newIndices[*index] = removed;
	}

	// Compact the objects, keeping their order
	u_int newSize = 0;
	for (size_t i = 0; i < objs.size(); ++i) {
		if (newIndices[i] == removed)
			removedObjs.push_back(std::move(objs[i]));
		else {
			newIndices[i] = newSize;
			if (newSize != i)
				objs[newSize] = std::move(objs[i]);
			++newSize;
		}
	}
	if (removedObjs.empty())
		return;
	objs.resize(newSize);

	// Update both indices in a single pass. The order of the remaining entries
	// doesn't change, so the sorted prefixes stay sorted.
	auto updateIndex = [&](auto &index, size_t &sortedSize) {
		size_t newEntry = 0, newSortedSize = 0;
		for (size_t i = 0; i < index.size(); ++i) {
			const u_int newIndex = newIndices[index[i].second];
			if (newIndex == removed)
				continue;
			index[newEntry++] = std::make_pair(index[i].first, newIndex);
			if (i < sortedSize)
				++newSortedSize;
		}
		index.resize(newEntry);
		sortedSize = newSortedSize;
	};
	updateIndex(nameIndex, nameSortedSize);
	updateIndex(ptrIndex, ptrSortedSize);

	// Merge the pending tails, so that the pending maps can be dropped
	EnsureSorted(true);
	pendingName.clear();
	pendingPtr.clear();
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
	std::shared_lock lock(indexMtx);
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
