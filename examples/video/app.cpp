#include "app.h"

#include "core/RigKitEngine.h"
#include "core/pack/MPack.h"
#include "packs/rigComponent/src/rigComponent.h"
#include "packs/rigImGui/src/ImGuiPanel.h"
#include "packs/rigImGui/src/MWindow.h"
#include "packs/rigImGui/src/Mui.h"
#include "packs/rigImGui/src/rigImGui.h"
#include "packs/rigVideo/src/VideoFileIo.h"
#include "packs/rigVideo/src/VideoHub.h"
#include "packs/rigVideo/src/rigVideo.h"
#include "rendering/U_gladGlfw.h"

#include <algorithm>
#include <cstdlib>
#include <imgui.h>
#include <spdlog/spdlog.h>

namespace {

class HubWindow : public rigkit::ImGuiPanel {
  public:
	HubWindow()
		: ImGuiPanel("Hub", ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking |
							 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar) {}

	void render() override {
		if (!isVisible()) {
			return;
		}
		const ImGuiViewport* vp = ImGui::GetMainViewport();
		const ImVec2 pad = ImGui::GetStyle().DisplayWindowPadding;
		ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + pad.x, vp->WorkPos.y + pad.y),
								ImGuiCond_FirstUseEver);
		ImGui::SetNextWindowSize(ImVec2(std::max(360.f, vp->WorkSize.x - pad.x * 2.f),
										std::max(280.f, vp->WorkSize.y - pad.y * 2.f)),
								 ImGuiCond_FirstUseEver);
		ImGuiPanel::render();
	}

  protected:
	void renderContents() override {
		ImGui::TextDisabled("video::VideoHub  |  capture devices");
		ImGui::Spacing();
		ImGui::Text("ffmpeg on PATH  %s",
					rigkit::video::ffmpegAvailable() ? "true" : "false");
		const auto devices = rigkit::video::VideoHub::instance().devices();
		ImGui::Text("cameras  %d", static_cast<int>(devices.size()));
		if (devices.empty()) {
			ImGui::TextDisabled("none plugged in");
		}
		for (const auto& d : devices) {
			ImGui::Text("%d  %s", d.index, d.name.c_str());
		}
	}
};

} // namespace

void VideoApp::setup() {
	spdlog::info("video - VideoHub device list");
	m_engine->setClearColor(0.09f, 0.10f, 0.12f, 1.0f);

	auto* packs = m_engine->getPackManager();
	if (!packs) {
		return;
	}
	packs->registerPack<rigkit::rigComponent>();
	packs->registerPack<rigkit::rigVideo>();
	packs->registerPack<rigkit::rigImGui>();
	packs->initAll();
	packs->setupAll();

	if (auto* ui = m_engine->getUiManager()) {
		auto* mui = dynamic_cast<rigkit::Mui*>(ui);
		if (auto* wm = mui ? mui->getWindowManager() : nullptr) {
			wm->createWindow<HubWindow>();
			wm->showWindow("Hub");
		}
	}

	if (const char* cap = std::getenv("RIGKIT_CAPTURE_PREVIEW")) {
		m_capture = (cap[0] != '\0' && cap[0] != '0');
	}
}

void VideoApp::update(float) {
	++m_frames;
	if (!m_capture || !m_engine) {
		return;
	}
	if (m_frames == 40) {
		if (auto* mui = dynamic_cast<rigkit::Mui*>(m_engine->getUiManager())) {
			mui->requestExportPng();
		}
	} else if (m_frames == 45) {
		if (GLFWwindow* win = m_engine->getWindow()) {
			glfwSetWindowShouldClose(win, GLFW_TRUE);
		}
	}
}
