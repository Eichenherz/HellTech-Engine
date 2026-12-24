#pragma once

#ifndef HELLTECH_IM_GUI_H
#define HELLTECH_IM_GUI_H

#include <imgui.h>
#include <ImGuiFileDialog.h>

#include <ht_fixed_string.h>

#include <System/Win32/win32_kbd_scancodes.h>

#include <ht_array.h>

struct im_gui_ctx
{
	ImGuiContext*	ctx = nullptr;
	ImGuiIO*		io	= nullptr;

	im_gui_ctx() = default;

	im_gui_ctx( u32 width, u32 height )
	{
		ctx = ImGui::CreateContext();
		ImGui::SetCurrentContext( ctx );
		ImGui::StyleColorsDark();
		io = &ImGui::GetIO();
		io->DisplaySize = { ( float ) width, ( float ) height };
		io->Fonts->AddFontDefault();
		io->Fonts->Build();
	}

	void UpdateTimeAndInputState( float elapsedSecs, const ht_input_state& inputState )
	{
		io->DeltaTime = elapsedSecs;
		io->MousePos = { inputState.mousePos.x, inputState.mousePos.y };
		io->MouseDown[ 0 ] = inputState.IsButtonDown( HT_MB_LEFT );
		io->MouseDown[ 1 ] = inputState.IsButtonDown( HT_MB_RIGHT );
		io->MouseDown[ 2 ] = inputState.IsButtonDown( HT_MB_MIDDLE );
		io->MouseDown[ 3 ] = inputState.IsButtonDown( HT_MB_4 );
		io->MouseDown[ 4 ] = inputState.IsButtonDown( HT_MB_5 );
	}
};

using imgui_widget_name = fixed_string<32>;

using imgui_window_name = fixed_string<32>;

enum class imgui_widget_type : u32
{
	BUTTON,
	CHECKBOX,
	RADIO,
	TEXT,           // ImGui::Text (read-only label)
	INPUT_TEXT,     // ImGui::InputText
	INPUT_INT,
	INPUT_FLOAT,
	DRAG_INT,
	DRAG_FLOAT,
	DRAG_FLOAT2,
	DRAG_FLOAT3,
	DRAG_FLOAT4,
	SLIDER_INT,
	SLIDER_FLOAT,
	COLOR3,         // ColorEdit3
	COLOR4,         // ColorEdit4
	COMBO,          // dropdown
	LISTBOX,
	TREE_NODE,
	COLLAPSING_HEADER,
	SEPARATOR,
	IMAGE,          // ImGui::Image
	PROGRESS_BAR,
	COUNT
};

using PFN_ImGuiWidgetAction = void( * )( const void* );

struct imgui_widget
{
	imgui_widget_name		name    = {};
	const void*				pData   = nullptr;
	PFN_ImGuiWidgetAction	Action  = nullptr;
	imgui_widget_type		type    = imgui_widget_type::COUNT;
};

constexpr u64 IMGUI_MAX_WIDGETS_PER_WINDOW = 8;

struct imgui_window
{
	inline_array<imgui_widget, IMGUI_MAX_WIDGETS_PER_WINDOW>	widgets;
	imgui_window_name			                                name;
	ImGuiWindowFlags			                                flags;
};

inline void ImGuiHandleWidget( const imgui_widget& widget )
{
	using enum imgui_widget_type;
	switch( widget.type )
	{
		case BUTTON:
		{
			if( ImGui::Button( std::data( widget.name ) ) )
			{
				widget.Action( widget.pData );
			}

			break;
		}
		case TEXT:
		{
			if( std::size( widget.name ) )
			{
				ImGui::Text( "%s\x20", std::data( widget.name ) );
				ImGui::SameLine();
			}

			if( widget.pData )
			{
				widget.Action( widget.pData );
			}

			break;
		}
		case CHECKBOX:
		{
			ImGui::Checkbox( std::data( widget.name ), ( bool* ) widget.pData );
			break;
		}
		default: break;
	}
}

template<u64 N>
void ImGuiTxt( const fixed_string<N>& txt )
{
	ImGui::TextUnformatted( std::data( txt ), std::end( txt ) );
}

inline void ImGuiPrintFloatAction( const void* pData )
{
	HT_ASSERT( pData );
	ImGui::Text( "%.2f", *( const float* ) pData );
}

inline void ImGuiRenderUI( std::span<const imgui_window> imguiWnds )
{
	static bool initialPosSet = false;

	ImGui::NewFrame();

	for( const imgui_window& imguiWnd : imguiWnds )
	{
		if( !initialPosSet )
		{
			ImGui::SetNextWindowPos( { ( float ) std::size( imguiWnd.name ) * ImGui::GetFontSize(), ImGui::GetFontSize() },
				ImGuiCond_FirstUseEver );
			ImGui::SetNextWindowSize( {}, ImGuiCond_FirstUseEver );
			initialPosSet = true;
		}

		ImGui::Begin( std::data( imguiWnd.name ), 0, imguiWnd.flags );
		for( const imgui_widget& widget : imguiWnd.widgets )
		{
			ImGuiHandleWidget( widget );
		}
		ImGui::End();
	}

	ImGui::Render();

	ImGui::EndFrame();
}

inline void ImGuiPrintPipelineStats( const void* pData )
{
    const borrowed_array<ht_pipeline_stats>& htPipelineStats = *( const borrowed_array<ht_pipeline_stats>* ) pData;
	for( const ht_pipeline_stats& ps : htPipelineStats )
	{
		if( ps.inputAssemblyVtxNum )
		{
		    ImGuiTxt( fixed_string<128>{ "{} IA vertices : {}", ps.name, ps.inputAssemblyVtxNum } );
		}
		if( ps.inputAssemblyPrimitiveNum )
		{
		    ImGuiTxt( fixed_string<128>{ "{} IA primitives : {}", ps.name, ps.inputAssemblyPrimitiveNum } );
		}
		if( ps.vsInvocationNum )
		{
		    ImGuiTxt( fixed_string<128>{ "{} VS invocations : {}", ps.name, ps.vsInvocationNum } );
		}
		if( ps.clipInvocationNum )
		{
		    ImGuiTxt( fixed_string<128>{ "{} Clip invocations : {}", ps.name, ps.clipInvocationNum } );
		}
		if( ps.clipPrimitiveNum )
		{
		    ImGuiTxt( fixed_string<128>{ "{} Clip primitives : {}", ps.name, ps.clipPrimitiveNum } );
		}
		if( ps.psInvocationCount )
		{
		    ImGuiTxt( fixed_string<128>{ "{} PS invocations : {}", ps.name, ps.psInvocationCount } );
		}
		if( ps.csInvocationCount )
		{
		    ImGuiTxt( fixed_string<128>{ "{} CS invocations : {}", ps.name, ps.csInvocationCount } );
		}
	}
}

inline void HTAssembleUI( renderer_dbg_flags& rndDbgFlags, void* pTimedZones, void*	pPipeStats )
{
	bool vBuffPixelHash = rndDbgFlags.vBuffPixelHash;
	bool dbgDraw        = rndDbgFlags.dbgDraw;

	imgui_window imguiWnds[] = {
	    imgui_window{
	        .widgets = {
	            {
	                .pData = ( const void* ) g_pVirtualAllocator->committedInBytes,
	                .Action = []( const void* pData )
	                {
	                    ImGuiTxt( fixed_string<128>{ "Commited VMem MiB : {}", ( u64 ) pData / MB } );
	                },
	                .type   = imgui_widget_type::TEXT
	            },
	            {
	                .pData  = pTimedZones,
	                .Action = []( const void* pData )
	                {
	                    const borrowed_array<ht_timed_zone>& timedZones = *( const borrowed_array<ht_timed_zone>* ) pData;
	                    for( const ht_timed_zone& tz : timedZones )
	                    {
	                        ImGuiTxt( fixed_string<128>{ "{} : {}", tz.name, tz.timeMs } );
	                    }
	                },
	                .type   = imgui_widget_type::TEXT
	            },
                { .pData = pPipeStats, .Action = ImGuiPrintPipelineStats, .type = imgui_widget_type::TEXT }
	        },
            .name	= "Engine Stats",
            .flags	= ImGuiWindowFlags_NoScrollbar
        },
        imgui_window{
            .widgets = {
                { .name = " VBuffer PixelHash", .pData = &vBuffPixelHash, .type = imgui_widget_type::CHECKBOX },
                { .name = " Draw Inst AABBs", .pData = &dbgDraw, .type = imgui_widget_type::CHECKBOX },
                { .name = "Press F to freeze MainView", .type	= imgui_widget_type::TEXT },
                { .name = "\nPress L to toggle mesh LOD", .type = imgui_widget_type::TEXT },
                { .name = "\nPress K to toggle meshlet LOD", .type = imgui_widget_type::TEXT },
            },
            .name	= "Renderer Dbg Modes",
            .flags	= ImGuiWindowFlags_NoScrollbar
        }
	};

	ImGuiRenderUI( imguiWnds );

	rndDbgFlags.vBuffPixelHash  = vBuffPixelHash;
	rndDbgFlags.dbgDraw         = dbgDraw;
}

#endif //!HELLTECH_IM_GUI_H