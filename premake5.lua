project "GTA RenderHook"
	language "C++"
	kind "SharedLib"
	targetname "gtaRenderHook"
	-- An ASI is a DLL under a different extension.
	targetextension ".asi"
	targetdir(buildpath("bin"))

	filter "system:windows"
		defines {
			"_WINDOWS",
			"_USRDLL",
			"GTARENDERHOOK_EXPORTS",
			"GTA_SA",
			"GTASA",
			"PLUGIN_SGV_10US",
			"_MBCS",
			"_CRT_NON_CONFORMING_SWPRINTFS",
		}

		removedefines { "NOMINMAX" }

		removeincludedirs { path.join(dxdir, "Include") }
		removelibdirs { path.join(dxdir, "Lib/x86") }

		editandcontinue "Off"

	filter {}

	includedirs {
		"gtaRenderHook",
		"deps/AntTweakBar/include",
		"deps/tinyxml2",
		"deps/FastNoiseSIMD/FastNoiseSIMD",
		"deps/plugin-sdk/injector",
		"deps/plugin-sdk/plugin_sa",
		"deps/plugin-sdk/plugin_sa/game_sa",
		"deps/plugin-sdk/plugin_sa/game_sa/rw",
		"deps/plugin-sdk/shared",
		"deps/plugin-sdk/shared/game",
	}

	libdirs {
		"deps/AntTweakBar/lib",
		"deps/tinyxml2/Release-Lib",
		"deps/FastNoiseSIMD/FastNoiseSIMD/lib",
		"deps/plugin-sdk/output/lib",
	}

	links {
		"AntTweakBar.lib",
		"tinyxml2.lib",
		"FastNoiseSIMD.lib",
		"plugin.lib",
		"d3d11.lib",
		"dxgi.lib",
		"d3dcompiler.lib",
		"dxguid.lib",
		"user32.lib",
	}

	pchheader "stdafx.h"
	pchsource "gtaRenderHook/stdafx.cpp"
	forceincludes { "stdafx.h" }

	filter { "files:gtaRenderHook/dllmain.cpp" }
		flags { "NoPCH" }

	filter {}

	filter "configurations:Release or configurations:Nightly"
		defines { "NDEBUG" }

	filter {}

	vpaths {
		["Headers/*"] = { "gtaRenderHook/**.h" },
		["Sources/*"] = { "gtaRenderHook/**.cpp" },
		["*"] = "premake5.lua"
	}

	files {
		"premake5.lua",
		"gtaRenderHook/**.h",
		"gtaRenderHook/**.cpp",
	}

	removefiles {
		"gtaRenderHook/D3DEngine.cpp",
		"gtaRenderHook/D3DEngine.h",
		"gtaRenderHook/FastNoiseSIMD*.cpp",
	}

	filter "architecture:not x86"
		flags { "ExcludeFromBuild" }

	filter "system:not windows"
		flags { "ExcludeFromBuild" }
