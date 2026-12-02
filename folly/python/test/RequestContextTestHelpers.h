/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <Python.h>

namespace folly::python::test {

// Changes the RequestContext from C++ while this thread is attached to a new
// own-GIL subinterpreter that imports nothing. Returns how many context
// variables that left set in the subinterpreter, or -1 if it could not be
// created.
Py_ssize_t setContextInSubinterpreter();

// A legacy subinterpreter runs `importOwner`, which imports
// folly.request_context first and so makes it the owner, changes the
// RequestContext, and ends. The next legacy subinterpreter gets the owner's
// address, and the RequestContext changes again while attached to it. Each
// change stores how many context variables it left set. Returns 1 if the
// next interpreter got the owner's address, 0 if not, or -1 if an
// interpreter or the import failed.
int setContextInInterpreterReusingOwnerAddress(
    const char* importOwner, Py_ssize_t* ownerSet, Py_ssize_t* laterSet);

} // namespace folly::python::test
