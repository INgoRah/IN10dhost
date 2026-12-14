# Writes OUT with IN10DFS_GIT_HASH: the abbreviated last commit that
# touched the daemon's own sources (see `paths`), plus "-dirty" for
# uncommitted changes there. Commits and edits elsewhere (plugins, web,
# tests, docs) leave it unchanged, so the in10dfs binary stays byte-
# identical and a deploy (build.sh compares sha256) needs no restart.
# Empty in a Debian package build (dpkg-buildpackage and sbuild set
# DEB_*_ARCH, the sources are not a git checkout there anyway) or when
# git is not available.
# Run on every build; OUT is only rewritten when the hash changed, so
# nothing is recompiled for an unchanged stamp.
set(paths src include lib cmake toolchains CMakeLists.txt)
set(hash "")
if(NOT DEFINED ENV{DEB_BUILD_ARCH} AND NOT DEFINED ENV{DEB_HOST_ARCH})
	find_package(Git QUIET)
	if(GIT_FOUND)
		execute_process(
			COMMAND ${GIT_EXECUTABLE} -C ${SRC} log -1 --format=%h --abbrev=8 -- ${paths}
			OUTPUT_VARIABLE hash
			OUTPUT_STRIP_TRAILING_WHITESPACE
			ERROR_QUIET
			RESULT_VARIABLE res)
		if(NOT res EQUAL 0)
			set(hash "")
		elseif(NOT hash STREQUAL "")
			# tracked files only: untracked scratch files don't count
			execute_process(
				COMMAND ${GIT_EXECUTABLE} -C ${SRC} diff --quiet HEAD -- ${paths}
				RESULT_VARIABLE dirty
				ERROR_QUIET)
			if(dirty EQUAL 1)
				set(hash "${hash}-dirty")
			endif()
		endif()
	endif()
endif()

file(WRITE ${OUT}.tmp "#define IN10DFS_GIT_HASH \"${hash}\"\n")
configure_file(${OUT}.tmp ${OUT} COPYONLY)
file(REMOVE ${OUT}.tmp)
