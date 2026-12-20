// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

fn main() {
    println!("cargo:rerun-if-env-changed=MERCURY_VERSION_STRING");
    println!("cargo:rerun-if-env-changed=MERCURY_VERSION_TAG");
    println!("cargo:rerun-if-env-changed=MERCURY_GIT_COMMIT");
    println!("cargo:rerun-if-env-changed=MERCURY_BUILD_TYPE");
}
