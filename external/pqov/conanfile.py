import os

from conan import ConanFile
from conan.tools.files import copy, get


class PqovConan(ConanFile):
    """Upstream pqov sources, pinned by hash. Nothing is compiled here.

    The package only delivers `src/` and `utils/` of one upstream commit.
    `CMakeLists.txt` and `pqov_shim.c` next to this file build them as part
    of xahaud, so changes to our own code never depend on a re-export.
    """

    name = "pqov"
    version = "20261130"
    description = "UOV post-quantum signatures (upstream sources only)"
    license = ("CC0-1.0", "Apache-2.0")
    homepage = "https://github.com/pqov/pqov"
    no_copy_source = True

    def source(self):
        get(self, **self.conan_data["sources"][self.version], strip_root=True)

    def package(self):
        for folder in ("src", "utils"):
            copy(
                self,
                "*",
                os.path.join(self.source_folder, folder),
                os.path.join(self.package_folder, "upstream", folder),
            )
        copy(
            self,
            "LICENSE",
            self.source_folder,
            os.path.join(self.package_folder, "licenses"),
        )

    def package_info(self):
        # Not `pqov`: that name belongs to the targets CMakeLists.txt defines.
        self.cpp_info.set_property("cmake_file_name", "pqov_upstream")
        self.cpp_info.set_property("cmake_target_name", "pqov_upstream::sources")
        # Read by CMakeLists.txt as pqov_upstream_INCLUDE_DIR.
        self.cpp_info.includedirs = ["upstream"]
        self.cpp_info.libdirs = []
        self.cpp_info.bindirs = []
