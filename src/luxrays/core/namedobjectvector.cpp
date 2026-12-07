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

// Specialization (definition) of DefineObj for NamedObject
// Derived classes will rely on it
template<>
std::tuple< NamedObject&, std::unique_ptr<NamedObject> >
NamedObjectVector::DefineObj(std::unique_ptr<NamedObject>&& obj) {

	const std::string name = obj->GetName();

	auto it = name2index.find(name);
	if (it != name2index.end()) {
		// The object already exists in the container

		// Update name/object definition
		const u_int index = it->second;
		NamedObject *oldPtr = objs[index].get();
		std::swap(objs[index], obj);  // warning: obj now contains the old object

		// Get reference on new object in container
		auto& newObjRef = *objs[index];

		// Update index structures (name mapping is unchanged, only the
		// object pointer at this index changed)
		ptr2index.erase(oldPtr);
		ptr2index.emplace(objs[index].get(), index);

		// Return
		return std::make_tuple(std::ref(newObjRef), std::move(obj));

	} else {
		// The object does not already exist in the container

		// Add the new name/object definition
		const u_int index = objs.size();
		objs.push_back(std::move(obj));  // warning: obj is no more valid (moved...)

		auto& newObjRef = *objs.back();

		// Update index structures
		name2index.emplace(name, index);
		ptr2index.emplace(objs.back().get(), index);

		return std::make_tuple(std::ref(newObjRef), std::move(std::unique_ptr<NamedObject>()));
	}
}

u_int NamedObjectVector::DefineObjNew(std::string &&name, NamedObjectUPtr &&obj) {
	// Bulk-duplication insert: the caller guarantees the name is new and has
	// Reserve()d the container, so skip the duplicate-check find() and move
	// the name into the map instead of copying it twice
	const u_int index = (u_int)objs.size();
	objs.push_back(std::move(obj));
	name2index.emplace(std::move(name), index);
	ptr2index.emplace(objs.back().get(), index);
	return index;
}

u_int NamedObjectVector::DefineObjNewNoName(NamedObjectUPtr &&obj) {
	// Bulk insert for entries never looked up by name (e.g. instance meshes):
	// only the object vector and the pointer map are updated, skipping the
	// string hash/copy/node of name2index. The object keeps its name via
	// SetName, so GetName(index) and name-based listings still work.
	const u_int index = (u_int)objs.size();
	objs.push_back(std::move(obj));
	ptr2index.emplace(objs.back().get(), index);
	return index;
}

NamedObjectUPtr NamedObjectVector::DeleteObj(const u_int index) {
	// Swap-remove with the last object, fixing up both index maps
	if (objs.empty()) throw("Trying to delete an object in an empty container");
	if (index >= objs.size()) throw("Trying to delete an object past the end of the container");

	const u_int lastObjIndex = (u_int)objs.size() - 1;
	NamedObject *removedPtr = objs[index].get();

	if (lastObjIndex != index) {
		NamedObject *lastPtr = objs[lastObjIndex].get();
		std::swap(objs[index], objs[lastObjIndex]);
		// the moved object may or may not have a name entry (bulk entries
		// inserted with DefineObjNewNoName don't)
		const std::string &movedName = objs[index]->GetName();
		if (name2index.count(movedName))
			name2index.at(movedName) = index;
		ptr2index[lastPtr] = index;
	}
	{
		const std::string &removedName = removedPtr->GetName();
		if (name2index.count(removedName))
			name2index.erase(removedName);
	}
	ptr2index.erase(removedPtr);

	NamedObjectUPtr removed = std::move(objs.back());
	objs.pop_back();
	return removed;
}


bool NamedObjectVector::IsObjDefined(const string &name) const {
	return (name2index.find(name) != name2index.end());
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
	auto it = name2index.find(name);

	if (it == name2index.end())
		throw UndefinedNamedObjectError(
			"Reference to an undefined NamedObject name: " + name
		);
	else
		return it->second;
}

u_int NamedObjectVector::GetIndex(NamedObjectConstRef o) const {
	auto it = ptr2index.find(&o);

	if (it == ptr2index.end())
		throw UndefinedNamedObjectError(
			"Reference to an undefined NamedObject pointer: " + luxrays::ToString(&o)
		);
	else
		return it->second;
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

	if (lastObjIndex != removeObjIndex)
	{
		NamedObject *removedPtr = objs[removeObjIndex].get();
		NamedObject *lastPtr = objs[lastObjIndex].get();

		std::swap(objs[removeObjIndex], objs[lastObjIndex]);

		// redo links: the removed name/pointer are gone, the last object
		// moved to removeObjIndex
		name2index.erase(name);
		ptr2index.erase(removedPtr);
		name2index[objs[removeObjIndex]->GetName()] = removeObjIndex;
		ptr2index[lastPtr] = removeObjIndex;
	}
	else
	{
		// last
		name2index.erase(name);
		ptr2index.erase(objs[removeObjIndex].get());
	}

	// remove last
	NamedObjectUPtr ret = std::move(objs.back());
	objs.pop_back();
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

template<class MapType> void PrintMap(const MapType &map, ostream &os) {
	typedef typename MapType::const_iterator const_iterator;

	os << "Map[";

	os << "(";
	for (const_iterator i = map.begin(), iend = map.end(); i != iend; ++i) {
		if (i != map.begin())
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

	ss << "name2index[";
	PrintMap(name2index, ss);
	ss << "],\n";

	ss << "ptr2index[";
	PrintMap(ptr2index, ss);
	ss << "]\n";

	ss << "]";

	return ss.str();
}
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4
