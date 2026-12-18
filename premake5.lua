workspace "gmsv_binarytable"
    configurations { "Release" }
    location ("projects/" .. os.target())

-- 32-bit
project "gmsv_binarytable_32"
    kind "SharedLib"
    language "C++"
    cppdialect "C++17"
    architecture "x86"         -- 32-bit
    optimize "Speed"
    includedirs { "gmod-module-base/include/" }
    targetdir "build"       -- separate output folder
    symbols "On"
	targetname "gmsv_binarytable"
	targetextension ".dll"
	targetprefix ""
    files { "source/**.*" }

    filter "system:windows"
        targetsuffix "_win32"
        targetextension ".dll"
        staticruntime "On"
		
    filter "system:windows"
        buildoptions { "/O2" }

    filter { "configurations:Release", "system:windows" }
        linktimeoptimization "On"
	
    filter "system:linux"
        buildoptions { "-O2" }
        targetsuffix "_linux" -- gmod wants _linux not _linux32
        targetextension ".dll"
        -- All SIMD CRC variants live in source/CRC32.cpp and are selected at run time.

    filter { "configurations:Release", "system:not windows" }
        optimize "Speed"
        linktimeoptimization "On"



    filter {}


-- 64-bit
project "gmsv_binarytable_64"
    kind "SharedLib"
    language "C++"
    cppdialect "C++17"
    architecture "x86_64"      -- 64-bit
    optimize "Speed"
    includedirs { "gmod-module-base/include/" }
    targetdir "build"       -- separate output folder
    symbols "On"
	targetname "gmsv_binarytable"
	targetextension ".dll"
	targetprefix ""
    files { "source/**.*" }

    filter "system:windows"
        targetsuffix "_win64"
        targetextension ".dll"
        staticruntime "On"
		
    filter "system:windows"
        buildoptions { "/O2" }

    filter { "configurations:Release", "system:windows" }
        linktimeoptimization "On"
		
    filter "system:linux"
        buildoptions { "-O2" }
        targetsuffix "_linux64"
        targetextension ".dll"
        -- All SIMD CRC variants live in source/CRC32.cpp and are selected at run time.

    filter { "configurations:Release", "system:not windows" }
        optimize "Speed"
        linktimeoptimization "On"



    filter {}

