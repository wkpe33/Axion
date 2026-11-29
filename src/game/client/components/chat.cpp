#include <game/client/components/axion_hud_layout.h>
/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */

#include "chat.h"
#include <engine/shared/axion_cursor.h>
#include <engine/shared/axion_chat_reply.h>

#include <base/color.h>
#include <base/io.h>
#include <base/log.h>
#include <base/log_color.h>
#include <base/time.h>

#include <engine/editor.h>
#include <engine/external/regex.h>
#include <engine/font_icons.h>
#include <engine/graphics.h>
#include <engine/keys.h>
#include <engine/shared/config.h>
#include <engine/shared/csv.h>
#include <engine/textrender.h>

#include <generated/client_data.h>
#include <generated/protocol.h>
#include <generated/protocol7.h>

#include <game/client/animstate.h>
#include <game/client/axion_ui.h>
#include <game/client/components/censor.h>
#include <game/client/ui_scrollregion.h>
#include <game/client/components/scoreboard.h>
#include <game/client/components/skins.h>
#include <game/client/components/sounds.h>
#include <game/client/components/tclient/colored_parts.h>
#include <game/client/gameclient.h>
#include <game/localization.h>

char CChat::ms_aDisplayText[MAX_CHAT_LENGTH] = "";

CChat::CLine::CLine()
{
	m_TextContainerIndex.Reset();
	m_QuadContainerIndex = -1;
}

void CChat::CLine::Reset(CChat &This)
{
	if(This.m_SelectedLine >= 0 && &This.m_aLines[This.m_SelectedLine] == this) This.ResetHistoryInteraction();
	This.TextRender()->DeleteTextContainer(m_TextContainerIndex);
	This.Graphics()->DeleteQuadContainer(m_QuadContainerIndex);
	m_vGlyphs.clear(); m_SelectableText.clear(); m_Visible = false; m_aReplyName[0] = 0;
	m_Initialized = false;
	m_Axion = false;
	m_Time = 0;
	m_aText[0] = '\0';
	m_aName[0] = '\0';
	m_Friend = false;
	m_TimesRepeated = 0;
	m_pManagedTeeRenderInfo = nullptr;
	m_pTranslateResponse = nullptr;
}

CChat::CChat()
{
	m_Mode = MODE_NONE;

	m_Input.SetCalculateOffsetCallback([this]() { return m_IsInputCensored; });
	m_Input.SetDisplayTextCallback([this](char *pStr, size_t NumChars) {
		m_IsInputCensored = false;
		if(
			g_Config.m_ClStreamerMode &&
			(str_startswith(pStr, "/login ") ||
				str_startswith(pStr, "/register ") ||
				str_startswith(pStr, "/code ") ||
				str_startswith(pStr, "/timeout ") ||
				str_startswith(pStr, "/save ") ||
				str_startswith(pStr, "/load ")))
		{
			bool Censor = false;
			const size_t NumLetters = std::min(NumChars, sizeof(ms_aDisplayText) - 1);
			for(size_t i = 0; i < NumLetters; ++i)
			{
				if(Censor)
					ms_aDisplayText[i] = '*';
				else
					ms_aDisplayText[i] = pStr[i];
				if(pStr[i] == ' ')
				{
					Censor = true;
					m_IsInputCensored = true;
				}
			}
			ms_aDisplayText[NumLetters] = '\0';
			return ms_aDisplayText;
		}
		return pStr;
	});
}

void CChat::RegisterCommand(const char *pName, const char *pParams, const char *pHelpText)
{
	// Don't allow duplicate commands.
	for(const auto &Command : m_vServerCommands)
		if(str_comp(Command.m_aName, pName) == 0)
			return;

	m_vServerCommands.emplace_back(pName, pParams, pHelpText);
	m_ServerCommandsNeedSorting = true;
}

void CChat::UnregisterCommand(const char *pName)
{
	m_vServerCommands.erase(std::remove_if(m_vServerCommands.begin(), m_vServerCommands.end(), [pName](const CCommand &Command) { return str_comp(Command.m_aName, pName) == 0; }), m_vServerCommands.end());
}

void CChat::RebuildChat()
{
	for(auto &Line : m_aLines)
	{
		if(!Line.m_Initialized)
			continue;
		TextRender()->DeleteTextContainer(Line.m_TextContainerIndex);
		Graphics()->DeleteQuadContainer(Line.m_QuadContainerIndex);
		// recalculate sizes
		Line.m_aYOffset[0] = -1.0f;
		Line.m_aYOffset[1] = -1.0f;
	}
}

void CChat::ClearLines()
{
	for(auto &Line : m_aLines)
		Line.Reset(*this);
	m_PrevScoreBoardShowed = false;
	m_PrevShowChat = false;
}

void CChat::OnWindowResize()
{
	ResetHistoryInteraction();
	RebuildChat();
}

void CChat::Reset()
{
	ClearLines();
	ResetHistoryInteraction();
	m_HistoryScroll = 0;

	m_Show = false;
	m_CompletionUsed = false;
	m_CompletionChosen = -1;
	m_aCompletionBuffer[0] = 0;
	m_PlaceholderOffset = 0;
	m_PlaceholderLength = 0;
	m_pHistoryEntry = nullptr;
	m_PendingChatCounter = 0;
	m_LastChatSend = 0;
	m_CurrentLine = 0;
	m_IsInputCensored = false;
	m_EditingNewLine = true;
	m_ServerSupportsCommandInfo = false;
	m_ServerCommandsNeedSorting = false;
	m_aCurrentInputText[0] = '\0';
	DisableMode();
	m_vServerCommands.clear();

	for(int64_t &LastSoundPlayed : m_aLastSoundPlayed)
		LastSoundPlayed = 0;
}

void CChat::OnRelease()
{
	m_Show = false;
}

void CChat::OnStateChange(int NewState, int OldState)
{
	if(OldState == IClient::STATE_DEMOPLAYBACK || OldState <= IClient::STATE_CONNECTING)
		Reset();
}

void CChat::ConSay(IConsole::IResult *pResult, void *pUserData)
{
	((CChat *)pUserData)->SendChat(0, pResult->GetString(0));
}

void CChat::ConSayTeam(IConsole::IResult *pResult, void *pUserData)
{
	((CChat *)pUserData)->SendChat(1, pResult->GetString(0));
}

void CChat::ConChat(IConsole::IResult *pResult, void *pUserData)
{
	const char *pMode = pResult->GetString(0);
	if(str_comp(pMode, "all") == 0)
		((CChat *)pUserData)->EnableMode(0);
	else if(str_comp(pMode, "team") == 0)
		((CChat *)pUserData)->EnableMode(1);
	else
		log_error("chat", "expected all or team as mode");

	if(pResult->GetString(1)[0] || g_Config.m_ClChatReset)
		((CChat *)pUserData)->m_Input.Set(pResult->GetString(1));
}

void CChat::ConShowChat(IConsole::IResult *pResult, void *pUserData)
{
	((CChat *)pUserData)->m_Show = pResult->GetInteger(0) != 0;
}

void CChat::ConEcho(IConsole::IResult *pResult, void *pUserData)
{
	((CChat *)pUserData)->Echo(pResult->GetString(0));
}

void CChat::ConClearChat(IConsole::IResult *pResult, void *pUserData)
{
	((CChat *)pUserData)->ClearLines();
}

void CChat::ConchainChatOld(IConsole::IResult *pResult, void *pUserData, IConsole::FCommandCallback pfnCallback, void *pCallbackUserData)
{
	pfnCallback(pResult, pCallbackUserData);
	((CChat *)pUserData)->RebuildChat();
}

void CChat::ConchainChatFontSize(IConsole::IResult *pResult, void *pUserData, IConsole::FCommandCallback pfnCallback, void *pCallbackUserData)
{
	pfnCallback(pResult, pCallbackUserData);
	CChat *pChat = (CChat *)pUserData;
	pChat->EnsureCoherentWidth();
	pChat->RebuildChat();
}

void CChat::ConchainChatWidth(IConsole::IResult *pResult, void *pUserData, IConsole::FCommandCallback pfnCallback, void *pCallbackUserData)
{
	pfnCallback(pResult, pCallbackUserData);
	CChat *pChat = (CChat *)pUserData;
	pChat->EnsureCoherentFontSize();
	pChat->RebuildChat();
}

void CChat::Echo(const char *pString)
{
	AddLine(CLIENT_MSG, 0, pString);
}

void CChat::OnConsoleInit()
{
	Console()->Register("say", "r[message]", CFGFLAG_CLIENT, ConSay, this, "Say in chat");
	Console()->Register("say_team", "r[message]", CFGFLAG_CLIENT, ConSayTeam, this, "Say in team chat");
	Console()->Register("chat", "s['team'|'all'] ?r[message]", CFGFLAG_CLIENT, ConChat, this, "Enable chat with all/team mode");
	Console()->Register("+show_chat", "", CFGFLAG_CLIENT, ConShowChat, this, "Show chat");
	Console()->Register("echo", "r[message]", CFGFLAG_CLIENT | CFGFLAG_STORE, ConEcho, this, "Echo the text in chat window");
	Console()->Register("clear_chat", "", CFGFLAG_CLIENT | CFGFLAG_STORE, ConClearChat, this, "Clear chat messages");
}

void CChat::OnInit()
{
	Reset();
	Console()->Chain("cl_chat_old", ConchainChatOld, this);
	Console()->Chain("cl_chat_size", ConchainChatFontSize, this);
	Console()->Chain("cl_chat_width", ConchainChatWidth, this);
}

static int TranslateBackendIndex()
{
	for(size_t i = 0; i < g_aTranslateBackends.size(); ++i)
		if(str_comp_nocase(g_Config.m_TcTranslateBackend, g_aTranslateBackends[i].m_pValue) == 0)
			return (int)i;
	return 0;
}

static float TranslateSettingsPopupHeight(bool NeedsEndpointConfig)
{
	constexpr float RowHeight = 20.0f;
	constexpr float Gap = 3.0f;
	constexpr float BottomPadding = 12.0f;
	constexpr float RowsWithGap = RowHeight + Gap;
	float Height = RowsWithGap * 6 + Gap + RowHeight;
	if(NeedsEndpointConfig)
		Height += RowHeight + Gap + RowHeight;
	return Height + BottomPadding;
}

void CChat::OpenTranslateSettingsPopup()
{
	const float PopupWidth = 330.0f;
	const float PopupHeight = TranslateSettingsPopupHeight(true);
	const float PopupX = std::clamp(m_TranslateButtonUiRect.x + m_TranslateButtonUiRect.w / 2.0f - PopupWidth / 2.0f, 0.0f, std::max(0.0f, Ui()->Screen()->w - PopupWidth));
	const float PopupY = std::max(0.0f, m_TranslateButtonUiRect.y - PopupHeight - 4.0f);
	Ui()->DoPopupMenu(&m_TranslateSettingsPopupId, PopupX, PopupY, PopupWidth, PopupHeight, this, PopupTranslateSettings);
}

CUi::EPopupMenuFunctionResult CChat::PopupTranslateSettings(void *pContext, CUIRect View, bool Active)
{
	CChat *pChat = static_cast<CChat *>(pContext);
	(void)Active;

	static const std::vector<STranslateLanguage> s_vSourceLanguages = {
		{"Auto", "auto"}, {"Russian", "ru"}, {"English", "en"}, {"German", "de"},
		{"French", "fr"}, {"Spanish", "es"}, {"Polish", "pl"}, {"Chinese", "zh"},
		{"Portuguese", "pt"}, {"Turkish", "tr"},
	};
	static CUi::SDropDownState s_IncomingSourceState;
	static CUi::SDropDownState s_IncomingTargetState;
	static CUi::SDropDownState s_OutgoingSourceState;
	static CUi::SDropDownState s_OutgoingTargetState;
	static CUi::SDropDownState s_BackendState;
	static CScrollRegion s_IncomingSourceScroll;
	static CScrollRegion s_IncomingTargetScroll;
	static CScrollRegion s_OutgoingSourceScroll;
	static CScrollRegion s_OutgoingTargetScroll;
	static CScrollRegion s_BackendScroll;
	s_IncomingSourceState.m_SelectionPopupContext.m_pScrollRegion = &s_IncomingSourceScroll;
	s_IncomingTargetState.m_SelectionPopupContext.m_pScrollRegion = &s_IncomingTargetScroll;
	s_OutgoingSourceState.m_SelectionPopupContext.m_pScrollRegion = &s_OutgoingSourceScroll;
	s_OutgoingTargetState.m_SelectionPopupContext.m_pScrollRegion = &s_OutgoingTargetScroll;
	s_BackendState.m_SelectionPopupContext.m_pScrollRegion = &s_BackendScroll;

	std::vector<const char *> BackendNames;
	for(const STranslateBackendInfo &Backend : g_aTranslateBackends)
		BackendNames.push_back(Backend.m_pName);
	int BackendIndex = TranslateBackendIndex();
	static std::vector<const char *> SourceNames;

	const STranslateBackendInfo &Backend = g_aTranslateBackends[BackendIndex];
	std::vector<const char *> TargetNames;
	for(const STranslateLanguage &Language : Backend.m_vLanguages)
		TargetNames.push_back(Language.m_pName);
	SourceNames.clear();
	for(const STranslateLanguage &Language : s_vSourceLanguages)
		SourceNames.push_back(Language.m_pName);

	const float RowHeight = 20.0f;
	const float Gap = 3.0f;
	const float FontSize = 11.0f;
	CUIRect Row;
	View.HSplitTop(RowHeight, &Row, &View);
	if(pChat->GameClient()->m_Menus.DoButton_CheckBox(&pChat->m_TranslateMessageButtonToggle, Localize("Message button"), g_Config.m_AxTranslateMessageButton, &Row))
		g_Config.m_AxTranslateMessageButton ^= 1;
	View.HSplitTop(Gap, nullptr, &View);

	auto RenderLanguagePair = [&](char *pSource, size_t SourceSize, char *pTarget, size_t TargetSize, CUi::SDropDownState &SourceState, CUi::SDropDownState &TargetState) {
		CUIRect Pair, Source, Arrow, Target;
		View.HSplitTop(RowHeight, &Pair, &View);
		Pair.VSplitLeft((Pair.w - 20.0f) / 2.0f, &Source, &Pair);
		Pair.VSplitLeft(20.0f, &Arrow, &Target);
		pChat->Ui()->DoLabel(&Arrow, "→", FontSize, TEXTALIGN_MC);
		const int SourceIndex = TranslateLanguageIndex(s_vSourceLanguages, pSource);
		const int NewSourceIndex = pChat->Ui()->DoDropDown(&Source, SourceIndex, SourceNames.data(), SourceNames.size(), SourceState);
		if(NewSourceIndex != SourceIndex)
			str_copy(pSource, s_vSourceLanguages[NewSourceIndex].m_pCode, SourceSize);
		const int TargetIndex = TranslateLanguageIndex(Backend.m_vLanguages, pTarget);
		const int NewTargetIndex = pChat->Ui()->DoDropDown(&Target, TargetIndex, TargetNames.data(), TargetNames.size(), TargetState);
		if(NewTargetIndex != TargetIndex)
			str_copy(pTarget, Backend.m_vLanguages[NewTargetIndex].m_pCode, TargetSize);
	};

	RenderLanguagePair(g_Config.m_AxTranslateIncomingSource, sizeof(g_Config.m_AxTranslateIncomingSource),
		g_Config.m_TcTranslateTarget, sizeof(g_Config.m_TcTranslateTarget), s_IncomingSourceState, s_IncomingTargetState);
	View.HSplitTop(Gap, nullptr, &View);
	View.HSplitTop(RowHeight, &Row, &View);
	if(pChat->GameClient()->m_Menus.DoButton_CheckBox(&pChat->m_TranslateSettingsOutgoingButton, Localize("Yours"), g_Config.m_TcTranslateOutgoing, &Row))
		g_Config.m_TcTranslateOutgoing ^= 1;
	View.HSplitTop(Gap, nullptr, &View);
	RenderLanguagePair(g_Config.m_AxTranslateOutgoingSource, sizeof(g_Config.m_AxTranslateOutgoingSource),
		g_Config.m_TcTranslateOutgoingTarget, sizeof(g_Config.m_TcTranslateOutgoingTarget), s_OutgoingSourceState, s_OutgoingTargetState);
	View.HSplitTop(Gap, nullptr, &View);
	View.HSplitTop(RowHeight, &Row, &View);
	if(pChat->GameClient()->m_Menus.DoButton_CheckBox(&pChat->m_TranslateSettingsPunctuationButton, Localize("Remove apostrophes"), g_Config.m_AxTranslateOutgoingStripPunctuation, &Row))
		g_Config.m_AxTranslateOutgoingStripPunctuation ^= 1;
	View.HSplitTop(Gap, nullptr, &View);
	const STranslateBackendInfo &BackendConfig = g_aTranslateBackends[BackendIndex];
	if(BackendConfig.m_NeedsEndpointConfig)
	{
		static CLineInput s_TranslateEndpoint(g_Config.m_TcTranslateEndpoint, sizeof(g_Config.m_TcTranslateEndpoint));
		static CLineInput s_TranslateKey(g_Config.m_TcTranslateKey, sizeof(g_Config.m_TcTranslateKey));
		const bool IsDeepLBackend = str_comp_nocase(BackendConfig.m_pValue, "deepl") == 0;
		s_TranslateEndpoint.SetEmptyText(IsDeepLBackend ? "https://api-free.deepl.com/v2/translate" : "http://localhost:5000/translate");
		s_TranslateKey.SetEmptyText(IsDeepLBackend ? "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx:fx" : "optional API key");
		View.HSplitTop(RowHeight, &Row, &View);
		CUIRect Label;
		Row.VSplitLeft(90.0f, &Label, &Row);
		pChat->Ui()->DoLabel(&Label, Localize("Endpoint"), FontSize, TEXTALIGN_ML);
		pChat->Ui()->DoEditBox(&s_TranslateEndpoint, &Row, FontSize);
		View.HSplitTop(Gap, nullptr, &View);
		View.HSplitTop(RowHeight, &Row, &View);
		Row.VSplitLeft(90.0f, &Label, &Row);
		pChat->Ui()->DoLabel(&Label, Localize("API key"), FontSize, TEXTALIGN_ML);
		pChat->Ui()->DoEditBox(&s_TranslateKey, &Row, FontSize);
		View.HSplitTop(Gap, nullptr, &View);
		pChat->m_TranslateSettingsInputActive = s_TranslateEndpoint.IsActive() || s_TranslateKey.IsActive() ||
			pChat->Ui()->ActiveItem() == &s_TranslateEndpoint || pChat->Ui()->ActiveItem() == &s_TranslateKey;
	}
	else
		pChat->m_TranslateSettingsInputActive = false;
	View.HSplitTop(RowHeight, &Row, &View);
	Row.VSplitLeft(90.0f, nullptr, &Row);
	const int NewBackendIndex = pChat->Ui()->DoDropDown(&Row, BackendIndex, BackendNames.data(), BackendNames.size(), s_BackendState);
	if(NewBackendIndex != BackendIndex)
		str_copy(g_Config.m_TcTranslateBackend, g_aTranslateBackends[NewBackendIndex].m_pValue);

	return CUi::POPUP_KEEP_OPEN;
}

void CChat::RenderTranslateSettingsButton(const CUIRect &ButtonRect)
{
	const bool Hovered = Ui()->MouseHovered(&ButtonRect);
	const bool Active = g_Config.m_TcTranslateOutgoing;
	const bool Open = Ui()->IsPopupOpen(&m_TranslateSettingsPopupId);
	const ColorRGBA IconColor = Open ? ColorRGBA(0.5f, 0.65f, 1.0f, 1.0f) :
		(Active ? ColorRGBA(0.35f, 0.85f, 0.45f, 1.0f) : ColorRGBA(1.0f, 1.0f, 1.0f, Hovered ? 1.0f : 0.8f));
	const float IconSize = ButtonRect.h * 1.65f;
	TextRender()->SetFontPreset(EFontPreset::ICON_FONT);
	TextRender()->SetRenderFlags(ETextRenderFlags::TEXT_RENDER_FLAG_ONLY_ADVANCE_WIDTH |
		ETextRenderFlags::TEXT_RENDER_FLAG_NO_X_BEARING |
		ETextRenderFlags::TEXT_RENDER_FLAG_NO_Y_BEARING |
		ETextRenderFlags::TEXT_RENDER_FLAG_NO_PIXEL_ALIGNMENT |
		ETextRenderFlags::TEXT_RENDER_FLAG_NO_OVERSIZE);
	TextRender()->TextColor(IconColor);
	Ui()->DoLabel(&ButtonRect, FontIcon::EARTH_AMERICAS, IconSize, TEXTALIGN_MC);
	TextRender()->SetRenderFlags(0);
	TextRender()->SetFontPreset(EFontPreset::DEFAULT_FONT);
	TextRender()->TextColor(TextRender()->DefaultTextColor());
}

bool CChat::AxionTargetAvailable() const
{
	return m_Mode == MODE_ALL && !m_SearchActive && g_Config.m_AxNetworkEnabled && g_Config.m_AxNetworkChat &&
		Client()->State() == IClient::STATE_ONLINE && !GameClient()->m_Menus.IsActive();
}

bool CChat::OnInput(const IInput::CEvent &Event)
{
	const bool Demo = Client()->State() == IClient::STATE_DEMOPLAYBACK;
	if(Demo && (Event.m_Flags & IInput::FLAG_PRESS) && Event.m_Key == KEY_F && Input()->ModifierIsPressed())
	{
		ToggleDemoChatSearch();
		return true;
	}
	if(m_Mode == MODE_NONE && !(Demo && m_SearchActive))
		return false;
	const bool Pressed = (Event.m_Flags & IInput::FLAG_PRESS) != 0;
	if(AxionTargetAvailable() && Pressed &&
		((Event.m_Key == KEY_MOUSE_1 && m_AxionTargetRect.Inside(HistoryMouse())) ||
			(Event.m_Key == KEY_TAB && (Input()->KeyIsPressed(KEY_LCTRL) || Input()->KeyIsPressed(KEY_RCTRL)))))
	{
		if(Event.m_Key == KEY_MOUSE_1)
			g_Config.m_AxNetworkWriteAxion = HistoryMouse().x >= m_AxionTargetRect.x + m_AxionTargetRect.w / 2;
		else
			g_Config.m_AxNetworkWriteAxion ^= 1;
		return true;
	}
	const bool PopupOpen = Ui()->IsPopupOpen(&m_TranslateSettingsPopupId);
	if(PopupOpen && (Event.m_Flags & IInput::FLAG_PRESS) && Event.m_Key == KEY_ESCAPE)
	{
		Ui()->ClosePopupMenus();
		m_TranslateSettingsInputActive = false;
		return true;
	}
	if(m_TranslateButtonRectValid && Event.m_Key == KEY_MOUSE_1)
	{
		const bool Inside = m_TranslateButtonRect.Inside(HistoryMouse());
		if(Event.m_Flags & IInput::FLAG_PRESS)
		{
			m_TranslateButtonPressed = Inside;
			if(Inside)
				return true;
		}
		if((Event.m_Flags & IInput::FLAG_RELEASE) && m_TranslateButtonPressed)
		{
			m_TranslateButtonPressed = false;
			if(Inside)
			{
				if(Input()->ShiftIsPressed())
					GameClient()->m_Translate.ToggleShiftClick();
				else if(PopupOpen)
					Ui()->ClosePopupMenus();
				else
				{
					m_Input.Deactivate();
					OpenTranslateSettingsPopup();
				}
			}
			return true;
		}
	}
	if(PopupOpen)
	{
		Ui()->OnInput(Event);
		return true;
	}
	if((Event.m_Flags & IInput::FLAG_PRESS) && Event.m_Key == KEY_F && Input()->ModifierIsPressed())
	{
		SetHistorySearch(!m_SearchActive);
		return true;
	}
	if(m_SearchActive)
	{
		if(Demo && Event.m_Key >= KEY_MOUSE_1 && Event.m_Key <= KEY_MOUSE_3)
			return false;
		if((Event.m_Flags & IInput::FLAG_PRESS) && Event.m_Key == KEY_ESCAPE)
			SetHistorySearch(false);
		else if(Event.m_Key == KEY_MOUSE_WHEEL_UP || Event.m_Key == KEY_MOUSE_WHEEL_DOWN)
			HistoryInput(Event);
		else if(Event.m_Key != KEY_RETURN && Event.m_Key != KEY_KP_ENTER)
		{
			m_SearchInput.ProcessInput(Event);
			if(m_SearchInput.WasChanged())
				m_HistoryScroll = 0;
		}
		return true;
	}
	if(HistoryInput(Event)) return true;

	if(Event.m_Flags & IInput::FLAG_PRESS && Event.m_Key == KEY_ESCAPE)
	{
		DisableMode();
		GameClient()->OnRelease();
		if(g_Config.m_ClChatReset)
		{
			m_Input.Clear();
			m_pHistoryEntry = nullptr;
		}
	}
	else if(Event.m_Flags & IInput::FLAG_PRESS && (Event.m_Key == KEY_RETURN || Event.m_Key == KEY_KP_ENTER))
	{
		if(AxionTargetAvailable() && g_Config.m_AxNetworkWriteAxion)
		{
			if(!m_Input.IsEmpty() && !GameClient()->m_AxionNetwork.SendChat(m_Input.GetString()))
			{
				AddLine(CLIENT_MSG, 0, Localize("Could not send to Axion"));
				return true;
			}
			m_pHistoryEntry = nullptr;
			DisableMode();
			GameClient()->OnRelease();
			m_Input.Clear();
			return true;
		}
		if(m_ServerCommandsNeedSorting)
		{
			std::sort(m_vServerCommands.begin(), m_vServerCommands.end());
			m_ServerCommandsNeedSorting = false;
		}

		if(GameClient()->m_BindChat.ChatDoBinds(m_Input.GetString()))
			; // Do nothing as bindchat was executed
		else if(GameClient()->m_TClient.ChatDoSpecId(m_Input.GetString()))
			; // Do nothing as specid was executed
		else if(GameClient()->m_Translate.ChatDoTranslateOutgoing(m_Mode == MODE_TEAM ? 1 : 0, m_Input.GetString()))
			; // Do nothing as outgoing translate was queued
		else
			SendChatQueued(m_Input.GetString());
		m_pHistoryEntry = nullptr;
		DisableMode();
		GameClient()->OnRelease();
		m_Input.Clear();
	}
	if(Event.m_Flags & IInput::FLAG_PRESS && Event.m_Key == KEY_TAB)
	{
		if(AxionTargetAvailable() && g_Config.m_AxNetworkWriteAxion)
		{
			std::string Prefix(m_Input.GetString(), m_Input.GetCursorOffset());
			const size_t Space = Prefix.find_last_of(' ');
			const size_t Start = Space == std::string::npos ? 0 : Space + 1;
			Prefix.erase(0, Start);
			if(!Prefix.empty())
			{
				for(const auto &User : GameClient()->m_AxionNetwork.Users())
				{
					if(str_utf8_find_nocase(User.m_Name.c_str(), Prefix.c_str()) != User.m_Name.c_str())
						continue;
					const auto Replacement = User.m_Name + (Start == 0 ? ": " : " ");
					m_Input.SetRange(Replacement.c_str(), Start, m_Input.GetCursorOffset());
					break;
				}
			}
			return true;
		}
		const bool ShiftPressed = Input()->ShiftIsPressed();

		// fill the completion buffer
		if(!m_CompletionUsed)
		{
			const char *pCursor = m_Input.GetString() + m_Input.GetCursorOffset();
			for(size_t Count = 0; Count < m_Input.GetCursorOffset() && *(pCursor - 1) != ' '; --pCursor, ++Count)
				;
			m_PlaceholderOffset = pCursor - m_Input.GetString();

			for(m_PlaceholderLength = 0; *pCursor && *pCursor != ' '; ++pCursor)
				++m_PlaceholderLength;

			str_truncate(m_aCompletionBuffer, sizeof(m_aCompletionBuffer), m_Input.GetString() + m_PlaceholderOffset, m_PlaceholderLength);
		}

		if(!m_CompletionUsed && m_aCompletionBuffer[0] != '/')
		{
			// Create the completion list of player names through which the player can iterate
			const char *PlayerName, *FoundInput;
			m_PlayerCompletionListLength = 0;
			for(auto &PlayerInfo : GameClient()->m_Snap.m_apInfoByName)
			{
				if(PlayerInfo)
				{
					PlayerName = GameClient()->m_aClients[PlayerInfo->m_ClientId].m_aName;
					FoundInput = str_utf8_find_nocase(PlayerName, m_aCompletionBuffer);
					if(FoundInput != nullptr)
					{
						m_aPlayerCompletionList[m_PlayerCompletionListLength].m_ClientId = PlayerInfo->m_ClientId;
						// The score for suggesting a player name is determined by the distance of the search input to the beginning of the player name
						m_aPlayerCompletionList[m_PlayerCompletionListLength].m_Score = (int)(FoundInput - PlayerName);
						m_PlayerCompletionListLength++;
					}
				}
			}
			std::stable_sort(m_aPlayerCompletionList, m_aPlayerCompletionList + m_PlayerCompletionListLength,
				[](const CRateablePlayer &Player1, const CRateablePlayer &Player2) -> bool {
					return Player1.m_Score < Player2.m_Score;
				});
		}

		if(GameClient()->m_BindChat.ChatDoAutocomplete(ShiftPressed))
		{
		}
		else if(m_aCompletionBuffer[0] == '/' && !m_vServerCommands.empty())
		{
			CCommand *pCompletionCommand = nullptr;

			const size_t NumCommands = m_vServerCommands.size();

			if(ShiftPressed && m_CompletionUsed)
				m_CompletionChosen--;
			else if(!ShiftPressed)
				m_CompletionChosen++;
			m_CompletionChosen = (m_CompletionChosen + 2 * NumCommands) % (2 * NumCommands);

			m_CompletionUsed = true;

			const char *pCommandStart = m_aCompletionBuffer + 1;
			for(size_t i = 0; i < 2 * NumCommands; ++i)
			{
				int SearchType;
				int Index;

				if(ShiftPressed)
				{
					SearchType = ((m_CompletionChosen - i + 2 * NumCommands) % (2 * NumCommands)) / NumCommands;
					Index = (m_CompletionChosen - i + NumCommands) % NumCommands;
				}
				else
				{
					SearchType = ((m_CompletionChosen + i) % (2 * NumCommands)) / NumCommands;
					Index = (m_CompletionChosen + i) % NumCommands;
				}

				auto &Command = m_vServerCommands[Index];

				if(str_startswith_nocase(Command.m_aName, pCommandStart))
				{
					pCompletionCommand = &Command;
					m_CompletionChosen = Index + SearchType * NumCommands;
					break;
				}
			}

			// insert the command
			if(pCompletionCommand)
			{
				char aBuf[MAX_CHAT_LENGTH];
				// add part before the name
				str_truncate(aBuf, sizeof(aBuf), m_Input.GetString(), m_PlaceholderOffset);

				// add the command
				str_append(aBuf, "/");
				str_append(aBuf, pCompletionCommand->m_aName);

				// add separator
				const char *pSeparator = pCompletionCommand->m_aParams[0] == '\0' ? "" : " ";
				str_append(aBuf, pSeparator);

				// add part after the name
				str_append(aBuf, m_Input.GetString() + m_PlaceholderOffset + m_PlaceholderLength);

				m_PlaceholderLength = str_length(pSeparator) + str_length(pCompletionCommand->m_aName) + 1;
				m_Input.Set(aBuf);
				m_Input.SetCursorOffset(m_PlaceholderOffset + m_PlaceholderLength);
			}
		}
		else
		{
			// find next possible name
			const char *pCompletionString = nullptr;
			if(m_PlayerCompletionListLength > 0)
			{
				// We do this in a loop, if a player left the game during the repeated pressing of Tab, they are skipped
				CGameClient::CClientData *pCompletionClientData;
				for(int i = 0; i < m_PlayerCompletionListLength; ++i)
				{
					if(ShiftPressed && m_CompletionUsed)
					{
						m_CompletionChosen--;
					}
					else if(!ShiftPressed)
					{
						m_CompletionChosen++;
					}
					if(m_CompletionChosen < 0)
					{
						m_CompletionChosen += m_PlayerCompletionListLength;
					}
					m_CompletionChosen %= m_PlayerCompletionListLength;
					m_CompletionUsed = true;

					pCompletionClientData = &GameClient()->m_aClients[m_aPlayerCompletionList[m_CompletionChosen].m_ClientId];
					if(!pCompletionClientData->m_Active)
					{
						continue;
					}

					pCompletionString = pCompletionClientData->m_aName;
					break;
				}
			}

			// insert the name
			if(pCompletionString)
			{
				char aBuf[MAX_CHAT_LENGTH];
				// add part before the name
				str_truncate(aBuf, sizeof(aBuf), m_Input.GetString(), m_PlaceholderOffset);

				// quote the name
				char aQuoted[128];
				if((m_Input.GetString()[0] == '/' || GameClient()->m_BindChat.CheckBindChat(m_Input.GetString())) && (str_find(pCompletionString, " ") || str_find(pCompletionString, "\"")))
				{
					// escape the name
					str_copy(aQuoted, "\"");
					char *pDst = aQuoted + str_length(aQuoted);
					str_escape(&pDst, pCompletionString, aQuoted + sizeof(aQuoted));
					str_append(aQuoted, "\"");

					pCompletionString = aQuoted;
				}

				// add the name
				str_append(aBuf, pCompletionString);

				// add separator
				const char *pSeparator = "";
				if(*(m_Input.GetString() + m_PlaceholderOffset + m_PlaceholderLength) != ' ')
					pSeparator = m_PlaceholderOffset == 0 ? ": " : " ";
				else if(m_PlaceholderOffset == 0)
					pSeparator = ":";
				if(*pSeparator)
					str_append(aBuf, pSeparator);

				// add part after the name
				str_append(aBuf, m_Input.GetString() + m_PlaceholderOffset + m_PlaceholderLength);

				m_PlaceholderLength = str_length(pSeparator) + str_length(pCompletionString);
				m_Input.Set(aBuf);
				m_Input.SetCursorOffset(m_PlaceholderOffset + m_PlaceholderLength);
			}
		}
	}
	else
	{
		// reset name completion process
		if(Event.m_Flags & IInput::FLAG_PRESS && Event.m_Key != KEY_TAB && Event.m_Key != KEY_LSHIFT && Event.m_Key != KEY_RSHIFT)
		{
			m_CompletionChosen = -1;
			m_CompletionUsed = false;
		}

		m_Input.ProcessInput(Event);
	}

	if(Event.m_Flags & IInput::FLAG_PRESS && Event.m_Key == KEY_UP)
	{
		if(m_EditingNewLine)
		{
			str_copy(m_aCurrentInputText, m_Input.GetString());
			m_EditingNewLine = false;
		}

		if(m_pHistoryEntry)
		{
			CHistoryEntry *pTest = m_History.Prev(m_pHistoryEntry);

			if(pTest)
				m_pHistoryEntry = pTest;
		}
		else
		{
			m_pHistoryEntry = m_History.Last();
		}

		if(m_pHistoryEntry)
			m_Input.Set(m_pHistoryEntry->m_aText);
	}
	else if(Event.m_Flags & IInput::FLAG_PRESS && Event.m_Key == KEY_DOWN)
	{
		if(m_pHistoryEntry)
			m_pHistoryEntry = m_History.Next(m_pHistoryEntry);

		if(m_pHistoryEntry)
		{
			m_Input.Set(m_pHistoryEntry->m_aText);
		}
		else if(!m_EditingNewLine)
		{
			m_Input.Set(m_aCurrentInputText);
			m_EditingNewLine = true;
		}
	}

	return true;
}

void CChat::EnableMode(int Team)
{
	if(Client()->State() == IClient::STATE_DEMOPLAYBACK)
		return;

	if(m_Mode == MODE_NONE)
	{
		if(Team)
			m_Mode = MODE_TEAM;
		else
			m_Mode = MODE_ALL;

		m_CompletionChosen = -1;
		m_CompletionUsed = false;
		m_Input.Activate(EInputPriority::CHAT);
	}
}

void CChat::DisableMode()
{
	SetHistorySearch(false);
	if(Ui()->IsPopupOpen(&m_TranslateSettingsPopupId))
		Ui()->ClosePopupMenus();
	m_TranslateButtonRectValid = m_TranslateButtonPressed = m_TranslateSettingsInputActive = false;
	ResetHistoryInteraction();
	m_HistoryScroll = 0;
	if(m_Mode != MODE_NONE)
	{
		m_Mode = MODE_NONE;
		m_Input.Deactivate();
	}
}

void CChat::OnMessage(int MsgType, void *pRawMsg)
{
	if(GameClient()->m_SuppressEvents)
		return;

	if(MsgType == NETMSGTYPE_SV_CHAT)
	{
		CNetMsg_Sv_Chat *pMsg = (CNetMsg_Sv_Chat *)pRawMsg;

		/*
		if(g_Config.m_ClCensorChat)
		{
			char aMessage[MAX_CHAT_LENGTH];
			str_copy(aMessage, pMsg->m_pMessage);
			GameClient()->m_Censor.CensorMessage(aMessage);
			AddLine(pMsg->m_ClientId, pMsg->m_Team, aMessage);
		}
		else
			AddLine(pMsg->m_ClientId, pMsg->m_Team, pMsg->m_pMessage);
		*/

		AddLine(pMsg->m_ClientId, pMsg->m_Team, pMsg->m_pMessage);

		if(Client()->State() != IClient::STATE_DEMOPLAYBACK &&
			pMsg->m_ClientId == SERVER_MSG)
		{
			StoreSave(pMsg->m_pMessage);
		}
	}
	else if(MsgType == NETMSGTYPE_SV_COMMANDINFO)
	{
		CNetMsg_Sv_CommandInfo *pMsg = (CNetMsg_Sv_CommandInfo *)pRawMsg;
		if(!m_ServerSupportsCommandInfo)
		{
			m_vServerCommands.clear();
			m_ServerSupportsCommandInfo = true;
		}
		RegisterCommand(pMsg->m_pName, pMsg->m_pArgsFormat, pMsg->m_pHelpText);
	}
	else if(MsgType == NETMSGTYPE_SV_COMMANDINFOREMOVE)
	{
		CNetMsg_Sv_CommandInfoRemove *pMsg = (CNetMsg_Sv_CommandInfoRemove *)pRawMsg;
		UnregisterCommand(pMsg->m_pName);
	}
}

bool CChat::LineShouldHighlight(const char *pLine, const char *pName)
{
	const char *pHit = str_utf8_find_nocase(pLine, pName);

	while(pHit)
	{
		int Length = str_length(pName);

		if(Length > 0 && (pLine == pHit || pHit[-1] == ' ') && (pHit[Length] == 0 || pHit[Length] == ' ' || pHit[Length] == '.' || pHit[Length] == '!' || pHit[Length] == ',' || pHit[Length] == '?' || pHit[Length] == ':'))
			return true;

		pHit = str_utf8_find_nocase(pHit + 1, pName);
	}

	return false;
}

static constexpr const char *SAVES_HEADER[] = {
	"Time",
	"Player",
	"Map",
	"Code",
};

// TODO: remove this in a few releases (in 2027 or later)
//       it got deprecated by CGameClient::StoreSave
void CChat::StoreSave(const char *pText)
{
	const char *pStart = str_find(pText, "Team successfully saved by ");
	const char *pMid = str_find(pText, ". Use '/load ");
	const char *pOn = str_find(pText, "' on ");
	const char *pEnd = str_find(pText, pOn ? " to continue" : "' to continue");

	if(!pStart || !pMid || !pEnd || pMid < pStart || pEnd < pMid || (pOn && (pOn < pMid || pEnd < pOn)))
		return;

	char aName[16];
	str_truncate(aName, sizeof(aName), pStart + 27, pMid - pStart - 27);

	char aSaveCode[64];

	str_truncate(aSaveCode, sizeof(aSaveCode), pMid + 13, (pOn ? pOn : pEnd) - pMid - 13);

	char aTimestamp[20];
	str_timestamp_format(aTimestamp, sizeof(aTimestamp), TimestampFormat::SPACE);

	const bool SavesFileExists = Storage()->FileExists(SAVES_FILE, IStorage::TYPE_SAVE);
	IOHANDLE File = Storage()->OpenFile(SAVES_FILE, IOFLAG_APPEND, IStorage::TYPE_SAVE);
	if(!File)
		return;

	const char *apColumns[4] = {
		aTimestamp,
		aName,
		GameClient()->Map()->BaseName(),
		aSaveCode,
	};

	if(!SavesFileExists)
	{
		CsvWrite(File, 4, SAVES_HEADER);
	}
	CsvWrite(File, 4, apColumns);
	io_close(File);
}

void CChat::AddAxionLine(const char *pName, const char *pText)
{
	if(m_HistoryScroll > 0)
		m_HistoryScroll = std::min(m_HistoryScroll + 1, MAX_LINES - 1);
	m_CurrentLine = (m_CurrentLine + 1) % MAX_LINES;
	CLine &Line = m_aLines[m_CurrentLine];
	Line.Reset(*this);
	Line.m_Initialized = true;
	Line.m_Axion = true;
	Line.m_Time = time();
	Line.m_aYOffset[0] = -1.0f;
	Line.m_aYOffset[1] = -1.0f;
	Line.m_ClientId = SERVER_MSG;
	Line.m_TeamNumber = 0;
	Line.m_Team = false;
	Line.m_Whisper = false;
	Line.m_NameColor = -2;
	Line.m_Highlighted = false;
	Line.m_CustomColor = TextRender()->DefaultTextColor();
	str_format(Line.m_aName, sizeof(Line.m_aName), "%s: ", pName);
	str_copy(Line.m_aReplyName, pName);
	str_copy(Line.m_aText, pText);
}

void CChat::AddLine(int ClientId, int Team, const char *pLine)
{
	if(*pLine == 0 ||
		(ClientId == SERVER_MSG && !g_Config.m_ClShowChatSystem) ||
		(ClientId >= 0 && (GameClient()->m_aClients[ClientId].m_aName[0] == '\0' || // unknown client
					  GameClient()->m_aClients[ClientId].m_ChatIgnore ||
					  (GameClient()->m_Snap.m_LocalClientId != ClientId && g_Config.m_ClShowChatFriends && !GameClient()->m_aClients[ClientId].m_Friend) ||
					  (GameClient()->m_Snap.m_LocalClientId != ClientId && g_Config.m_ClShowChatTeamMembersOnly && GameClient()->IsOtherTeam(ClientId) && GameClient()->m_Teams.Team(GameClient()->m_Snap.m_LocalClientId) != TEAM_FLOCK) ||
					  (GameClient()->m_Snap.m_LocalClientId != ClientId && GameClient()->m_aClients[ClientId].m_Foe))))
		return;

	// TClient
	if(ClientId == CLIENT_MSG && !g_Config.m_TcShowChatClient)
		return;

	// TClient
	if(([&]() {
		   if(ClientId == CLIENT_MSG || ClientId == SERVER_MSG)
			   return false;
		   for(const auto LocalClientId : GameClient()->m_aLocalIds)
			   if(LocalClientId == ClientId)
				   return false;
		   auto &Re = GameClient()->m_TClient.m_RegexChatIgnore;
		   return Re.error().empty() && Re.test(pLine);
	   })())
		return;

	// trim right and set maximum length to 256 utf8-characters
	int Length = 0;
	const char *pStr = pLine;
	const char *pEnd = nullptr;
	while(*pStr)
	{
		const char *pStrOld = pStr;
		int Code = str_utf8_decode(&pStr);

		// check if unicode is not empty
		if(!str_utf8_isspace(Code))
		{
			pEnd = nullptr;
		}
		else if(pEnd == nullptr)
		{
			pEnd = pStrOld;
		}

		if(++Length >= MAX_CHAT_LENGTH)
		{
			*(const_cast<char *>(pStr)) = '\0';
			break;
		}
	}
	if(pEnd != nullptr)
		*(const_cast<char *>(pEnd)) = '\0';

	if(*pLine == 0)
		return;

	bool Highlighted = false;

	auto &&FChatMsgCheckAndPrint = [](const CLine &Line) {
		ColorRGBA ChatLogColor = ColorRGBA(1.0f, 1.0f, 1.0f, 1.0f);
		if(Line.m_Highlighted)
		{
			ChatLogColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageHighlightColor));
		}
		else
		{
			if(Line.m_Friend && g_Config.m_ClMessageFriend)
				ChatLogColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageFriendColor));
			else if(Line.m_Team)
				ChatLogColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageTeamColor));
			else if(Line.m_ClientId == SERVER_MSG)
				ChatLogColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageSystemColor));
			else if(Line.m_ClientId == CLIENT_MSG)
				ChatLogColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageClientColor));
			else // regular message
				ChatLogColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageColor));
		}

		const char *pFrom;
		if(Line.m_Whisper)
			pFrom = "chat/whisper";
		else if(Line.m_Team)
			pFrom = "chat/team";
		else if(Line.m_ClientId == SERVER_MSG)
			pFrom = "chat/server";
		else if(Line.m_ClientId == CLIENT_MSG)
			pFrom = "chat/client";
		else
			pFrom = "chat/all";

		log_info_color(color_cast<LOG_COLOR>(ChatLogColor), pFrom, "%s%s%s", Line.m_aName, Line.m_ClientId >= 0 ? ": " : "", Line.m_aText);
	};

	// Custom color for new line
	std::optional<ColorRGBA> CustomColor = std::nullopt;
	if(ClientId == CLIENT_MSG)
		CustomColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageClientColor));

	CLine &PreviousLine = m_aLines[m_CurrentLine];

	// Team Number:
	// 0 = global; 1 = team; 2 = sending whisper; 3 = receiving whisper

	// If it's a client message, m_aText will have ": " prepended so we have to work around it.
	if(PreviousLine.m_Initialized &&
		PreviousLine.m_TeamNumber == Team &&
		PreviousLine.m_ClientId == ClientId &&
		str_comp(PreviousLine.m_aText, pLine) == 0 &&
		PreviousLine.m_CustomColor == CustomColor)
	{
		PreviousLine.m_TimesRepeated++;
		TextRender()->DeleteTextContainer(PreviousLine.m_TextContainerIndex);
		Graphics()->DeleteQuadContainer(PreviousLine.m_QuadContainerIndex);
		PreviousLine.m_Time = time();
		PreviousLine.m_aYOffset[0] = -1.0f;
		PreviousLine.m_aYOffset[1] = -1.0f;

		FChatMsgCheckAndPrint(PreviousLine);
		return;
	}

	if(m_HistoryScroll > 0) m_HistoryScroll = std::min(m_HistoryScroll + 1, MAX_LINES - 1);
	m_CurrentLine = (m_CurrentLine + 1) % MAX_LINES;

	CLine &CurrentLine = m_aLines[m_CurrentLine];
	CurrentLine.Reset(*this);
	CurrentLine.m_Initialized = true;
	CurrentLine.m_Time = time();
	CurrentLine.m_aYOffset[0] = -1.0f;
	CurrentLine.m_aYOffset[1] = -1.0f;
	CurrentLine.m_ClientId = ClientId;
	CurrentLine.m_TeamNumber = Team;
	CurrentLine.m_Team = Team == 1;
	CurrentLine.m_Whisper = Team >= 2;
	CurrentLine.m_NameColor = -2;
	CurrentLine.m_CustomColor = CustomColor;

	// check for highlighted name
	if(Client()->State() != IClient::STATE_DEMOPLAYBACK)
	{
		if(ClientId >= 0 && ClientId != GameClient()->m_aLocalIds[0] && ClientId != GameClient()->m_aLocalIds[1])
		{
			for(int LocalId : GameClient()->m_aLocalIds)
			{
				Highlighted |= LocalId >= 0 && LineShouldHighlight(pLine, GameClient()->m_aClients[LocalId].m_aName);
			}
		}
	}
	else
	{
		// on demo playback use local id from snap directly,
		// since m_aLocalIds isn't valid there
		Highlighted |= GameClient()->m_Snap.m_LocalClientId >= 0 && LineShouldHighlight(pLine, GameClient()->m_aClients[GameClient()->m_Snap.m_LocalClientId].m_aName);
	}
	CurrentLine.m_Highlighted = Highlighted;

	str_copy(CurrentLine.m_aText, pLine);

	if(CurrentLine.m_ClientId == SERVER_MSG)
	{
		str_copy(CurrentLine.m_aName, "*** ");
	}
	else if(CurrentLine.m_ClientId == CLIENT_MSG)
	{
		str_copy(CurrentLine.m_aName, "— ");
	}
	else
	{
		const auto &LineAuthor = GameClient()->m_aClients[CurrentLine.m_ClientId];
		str_copy(CurrentLine.m_aReplyName, LineAuthor.m_aName);

		if(LineAuthor.m_Active)
		{
			if(LineAuthor.m_Team == TEAM_SPECTATORS)
				CurrentLine.m_NameColor = TEAM_SPECTATORS;

			if(GameClient()->IsTeamPlay())
			{
				if(LineAuthor.m_Team == TEAM_RED)
					CurrentLine.m_NameColor = TEAM_RED;
				else if(LineAuthor.m_Team == TEAM_BLUE)
					CurrentLine.m_NameColor = TEAM_BLUE;
			}
		}

		if(Team == TEAM_WHISPER_SEND)
		{
			str_copy(CurrentLine.m_aName, "→");
			if(LineAuthor.m_Active)
			{
				str_append(CurrentLine.m_aName, " ");
				str_append(CurrentLine.m_aName, LineAuthor.m_aName);
			}
			CurrentLine.m_NameColor = TEAM_BLUE;
			CurrentLine.m_Highlighted = false;
			Highlighted = false;
		}
		else if(Team == TEAM_WHISPER_RECV)
		{
			str_copy(CurrentLine.m_aName, "←");
			if(LineAuthor.m_Active)
			{
				str_append(CurrentLine.m_aName, " ");
				str_append(CurrentLine.m_aName, LineAuthor.m_aName);
			}
			CurrentLine.m_NameColor = TEAM_RED;
			CurrentLine.m_Highlighted = true;
			Highlighted = true;
		}
		else
		{
			str_copy(CurrentLine.m_aName, LineAuthor.m_aName);
		}

		if(LineAuthor.m_Active)
		{
			CurrentLine.m_Friend = LineAuthor.m_Friend;
			CurrentLine.m_pManagedTeeRenderInfo = GameClient()->CreateManagedTeeRenderInfo(LineAuthor);
		}
	}

	FChatMsgCheckAndPrint(CurrentLine);

	// play sound
	int64_t Now = time();
	if(ClientId == SERVER_MSG)
	{
		if(Now - m_aLastSoundPlayed[CHAT_SERVER] >= time_freq() * 3 / 10)
		{
			if(g_Config.m_SndServerMessage)
			{
				GameClient()->m_Sounds.Play(CSounds::CHN_GUI, SOUND_CHAT_SERVER, 1.0f);
				m_aLastSoundPlayed[CHAT_SERVER] = Now;
			}
		}
	}
	else if(ClientId == CLIENT_MSG)
	{
		// No sound yet
	}
	else if(Highlighted && Client()->State() != IClient::STATE_DEMOPLAYBACK)
	{
		if(Now - m_aLastSoundPlayed[CHAT_HIGHLIGHT] >= time_freq() * 3 / 10)
		{
			char aBuf[1024];
			str_format(aBuf, sizeof(aBuf), "%s: %s", CurrentLine.m_aName, CurrentLine.m_aText);
			Client()->Notify("DDNet Chat", aBuf);
			if(g_Config.m_SndHighlight)
			{
				GameClient()->m_Sounds.Play(CSounds::CHN_GUI, SOUND_CHAT_HIGHLIGHT, 1.0f, g_Config.m_AxHighlightBackground ? ISound::FLAG_BACKGROUND : 0);
				m_aLastSoundPlayed[CHAT_HIGHLIGHT] = Now;
			}

			if(g_Config.m_ClEditor)
			{
				GameClient()->Editor()->UpdateMentions();
			}
		}
	}
	else if(Team != TEAM_WHISPER_SEND)
	{
		if(Now - m_aLastSoundPlayed[CHAT_CLIENT] >= time_freq() * 3 / 10)
		{
			bool PlaySound = CurrentLine.m_Team ? g_Config.m_SndTeamChat : g_Config.m_SndChat;
#if defined(CONF_VIDEORECORDER)
			if(IVideo::Current())
			{
				PlaySound &= (bool)g_Config.m_ClVideoShowChat;
			}
#endif
			if(PlaySound)
			{
				GameClient()->m_Sounds.Play(CSounds::CHN_GUI, SOUND_CHAT_CLIENT, 1.0f);
				m_aLastSoundPlayed[CHAT_CLIENT] = Now;
			}
		}
	}

	// TClient
	GameClient()->m_Translate.AutoTranslate(CurrentLine);
}

void CChat::OnPrepareLines(float y)
{
	float x = 5.0f;
	float FontSize = this->FontSize();

	const bool IsScoreBoardOpen = GameClient()->m_Scoreboard.IsActive() && (Graphics()->ScreenAspect() > 1.7f); // only assume scoreboard when screen ratio is widescreen(something around 16:9)
	const bool ShowLargeArea = m_SearchActive || m_Show || (m_Mode != MODE_NONE && g_Config.m_ClShowChat == 1) || g_Config.m_ClShowChat == 2;
	const bool ForceRecreate = IsScoreBoardOpen != m_PrevScoreBoardShowed || ShowLargeArea != m_PrevShowChat;
	m_PrevScoreBoardShowed = IsScoreBoardOpen;
	m_PrevShowChat = ShowLargeArea;

	const int TeeSize = MessageTeeSize();
	float RealMsgPaddingX = MessagePaddingX();
	float RealMsgPaddingY = MessagePaddingY();
	float RealMsgPaddingTee = TeeSize + MESSAGE_TEE_PADDING_RIGHT;

	if(g_Config.m_ClChatOld)
	{
		RealMsgPaddingX = 0;
		RealMsgPaddingY = 0;
		RealMsgPaddingTee = 0;
	}

	int64_t Now = time();
	float LineWidth = (IsScoreBoardOpen ? std::max(85.0f, FontSize * 85.0f / 6.0f) : g_Config.m_ClChatWidth) - (RealMsgPaddingX * 1.5f) - RealMsgPaddingTee;

	float HeightLimit = IsScoreBoardOpen ? 180.0f : (m_PrevShowChat ? 50.0f : 200.0f);
	float Begin = x;
	float TextBegin = Begin + RealMsgPaddingX / 2.0f;
	int OffsetType = IsScoreBoardOpen ? 1 : 0;

	for(int i = m_HistoryScroll; i < MAX_LINES; i++)
	{
		CLine &Line = m_aLines[((m_CurrentLine - i) + MAX_LINES) % MAX_LINES];
		if(!Line.m_Initialized)
			break;
		if(Now > Line.m_Time + 16 * time_freq() && !m_PrevShowChat)
			break;
		if(!MatchesHistorySearch(Line))
			continue;

		if(Line.m_TextContainerIndex.Valid() && !ForceRecreate)
			continue;

		TextRender()->DeleteTextContainer(Line.m_TextContainerIndex);
		Graphics()->DeleteQuadContainer(Line.m_QuadContainerIndex);

		char aClientId[16] = "";
		if(g_Config.m_ClShowIds && Line.m_ClientId >= 0 && Line.m_aName[0] != '\0')
		{
			GameClient()->FormatClientId(Line.m_ClientId, aClientId, EClientIdFormat::INDENT_AUTO);
		}

		char aCount[12];
		if(Line.m_ClientId < 0)
			str_format(aCount, sizeof(aCount), "[%d] ", Line.m_TimesRepeated + 1);
		else
			str_format(aCount, sizeof(aCount), " [%d]", Line.m_TimesRepeated + 1);

		const char *pText = Line.m_aText;
		if(Config()->m_ClStreamerMode && Line.m_ClientId == SERVER_MSG && !Line.m_Axion)
		{
			if(str_startswith(Line.m_aText, "Team save in progress. You'll be able to load with '/load ") && str_endswith(Line.m_aText, "'"))
			{
				pText = "Team save in progress. You'll be able to load with '/load *** *** ***'";
			}
			else if(str_startswith(Line.m_aText, "Team save in progress. You'll be able to load with '/load") && str_endswith(Line.m_aText, "if it fails"))
			{
				pText = "Team save in progress. You'll be able to load with '/load *** *** ***' if save is successful or with '/load *** *** ***' if it fails";
			}
			else if(str_startswith(Line.m_aText, "Team successfully saved by ") && str_endswith(Line.m_aText, " to continue"))
			{
				pText = "Team successfully saved by ***. Use '/load *** *** ***' to continue";
			}
		}

		const CColoredParts ColoredParts(pText, Line.m_ClientId == CLIENT_MSG);
		if(!ColoredParts.Colors().empty() && ColoredParts.Colors()[0].m_Index == 0)
			Line.m_CustomColor = ColoredParts.Colors()[0].m_Color;
		pText = ColoredParts.Text();

		const char *pTranslatedError = nullptr;
		const char *pTranslatedText = nullptr;
		const char *pTranslatedLanguage = nullptr;
		if(Line.m_pTranslateResponse != nullptr && Line.m_pTranslateResponse->m_Shown && Line.m_pTranslateResponse->m_Text[0])
		{
			// If hidden and there is translated text
			if(pText != Line.m_aText)
			{
				pTranslatedError = TCLocalize("Translated text hidden due to streamer mode");
			}
			else if(Line.m_pTranslateResponse->m_Error)
			{
				pTranslatedError = Line.m_pTranslateResponse->m_Text;
			}
			else
			{
				pTranslatedText = Line.m_pTranslateResponse->m_Text;
				if(Line.m_pTranslateResponse->m_Language[0] != '\0')
					pTranslatedLanguage = Line.m_pTranslateResponse->m_Language;
			}
		}

		// get the y offset (calculate it if we haven't done that yet)
		if(Line.m_aYOffset[OffsetType] < 0.0f)
		{
			CTextCursor MeasureCursor;
			MeasureCursor.SetPosition(vec2(TextBegin, 0.0f));
			MeasureCursor.m_FontSize = FontSize;
			MeasureCursor.m_Flags = 0;
			MeasureCursor.m_LineWidth = LineWidth;

			if(Line.m_ClientId >= 0 && Line.m_aName[0] != '\0')
			{
				MeasureCursor.m_X += RealMsgPaddingTee;

				if(Line.m_Friend && g_Config.m_ClMessageFriend)
				{
					TextRender()->TextEx(&MeasureCursor, "♥ ");
				}
			}

			if(Line.m_Axion)
				MeasureCursor.m_X += FontSize * 1.35f;
			TextRender()->TextEx(&MeasureCursor, aClientId);
			TextRender()->TextEx(&MeasureCursor, Line.m_aName);
			if(Line.m_TimesRepeated > 0)
				TextRender()->TextEx(&MeasureCursor, aCount);

			if(Line.m_ClientId >= 0 && Line.m_aName[0] != '\0')
			{
				TextRender()->TextEx(&MeasureCursor, ": ");
			}

			CTextCursor AppendCursor = MeasureCursor;
			AppendCursor.m_LongestLineWidth = 0.0f;
			if(!IsScoreBoardOpen && !g_Config.m_ClChatOld)
			{
				AppendCursor.m_StartX = MeasureCursor.m_X;
				AppendCursor.m_LineWidth -= MeasureCursor.m_LongestLineWidth;
			}

			if(pTranslatedText)
			{
				TextRender()->TextEx(&AppendCursor, pTranslatedText);
				if(pTranslatedLanguage)
				{
					TextRender()->TextEx(&AppendCursor, " [");
					TextRender()->TextEx(&AppendCursor, pTranslatedLanguage);
					TextRender()->TextEx(&AppendCursor, "]");
				}
				TextRender()->TextEx(&AppendCursor, "\n");
				AppendCursor.m_FontSize *= 0.8f;
				TextRender()->TextEx(&AppendCursor, pText);
				AppendCursor.m_FontSize /= 0.8f;
			}
			else if(pTranslatedError)
			{
				TextRender()->TextEx(&AppendCursor, pText);
				TextRender()->TextEx(&AppendCursor, "\n");
				AppendCursor.m_FontSize *= 0.8f;
				TextRender()->TextEx(&AppendCursor, pTranslatedError);
				AppendCursor.m_FontSize /= 0.8f;
			}
			else
			{
				TextRender()->TextEx(&AppendCursor, pText);
			}

			Line.m_aYOffset[OffsetType] = AppendCursor.Height() + RealMsgPaddingY;
		}

		y -= Line.m_aYOffset[OffsetType];

		// cut off if msgs waste too much space
		if(y < HeightLimit)
			break;

		// the position the text was created
		Line.m_TextYOffset = y + RealMsgPaddingY / 2.0f;

		int CurRenderFlags = TextRender()->GetRenderFlags();
		TextRender()->SetRenderFlags(CurRenderFlags | ETextRenderFlags::TEXT_RENDER_FLAG_NO_AUTOMATIC_QUAD_UPLOAD);

		Line.m_vGlyphs.clear(); Line.m_SelectableText.clear(); Line.m_CollectPart = 0;
		// reset the cursor
		CTextCursor LineCursor;
		LineCursor.m_pGlyphCallback = CollectHistoryGlyph;
		LineCursor.m_pGlyphCallbackData = &Line;
		LineCursor.SetPosition(vec2(TextBegin, Line.m_TextYOffset));
		LineCursor.m_FontSize = FontSize;
		LineCursor.m_LineWidth = LineWidth;

		// Message is from valid player
		if(Line.m_ClientId >= 0 && Line.m_aName[0] != '\0')
		{
			LineCursor.m_X += RealMsgPaddingTee;

			if(Line.m_Friend && g_Config.m_ClMessageFriend)
			{
				TextRender()->TextColor(color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageFriendColor)).WithAlpha(1.0f));
				TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &LineCursor, "♥ ");
			}
		}

		if(Line.m_Axion)
			LineCursor.m_X += FontSize * 1.35f;

		// render name
		ColorRGBA NameColor;
		if(Line.m_CustomColor)
			NameColor = *Line.m_CustomColor;
		else if(Line.m_ClientId == SERVER_MSG)
			NameColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageSystemColor));
		else if(Line.m_ClientId == CLIENT_MSG)
			NameColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageClientColor));
		else if(Line.m_ClientId >= 0 && g_Config.m_TcWarList && g_Config.m_TcWarListChat && GameClient()->m_WarList.GetAnyWar(Line.m_ClientId)) // TClient
			NameColor = GameClient()->m_WarList.GetPriorityColor(Line.m_ClientId);
		else if(Line.m_Team)
			NameColor = CalculateNameColor(ColorHSLA(g_Config.m_ClMessageTeamColor));
		else if(Line.m_NameColor == TEAM_RED)
			NameColor = ColorRGBA(1.0f, 0.5f, 0.5f, 1.0f);
		else if(Line.m_NameColor == TEAM_BLUE)
			NameColor = ColorRGBA(0.7f, 0.7f, 1.0f, 1.0f);
		else if(Line.m_NameColor == TEAM_SPECTATORS)
			NameColor = ColorRGBA(0.75f, 0.5f, 0.75f, 1.0f);
		else if(Line.m_ClientId >= 0 && g_Config.m_ClChatTeamColors && GameClient()->m_Teams.Team(Line.m_ClientId))
			NameColor = GameClient()->GetDDTeamColor(GameClient()->m_Teams.Team(Line.m_ClientId), 0.75f);
		else
			NameColor = ColorRGBA(0.8f, 0.8f, 0.8f, 1.0f);

		TextRender()->TextColor(NameColor);
		TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &LineCursor, aClientId);
		Line.m_CollectPart = 1;
		TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &LineCursor, Line.m_aName);
		Line.m_CollectPart = 0;

		if(Line.m_TimesRepeated > 0)
		{
			TextRender()->TextColor(1.0f, 1.0f, 1.0f, 0.3f);
			TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &LineCursor, aCount);
		}

		if(Line.m_ClientId >= 0 && Line.m_aName[0] != '\0')
		{
			TextRender()->TextColor(NameColor);
			TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &LineCursor, ": ");
		}

		ColorRGBA Color;
		if(Line.m_CustomColor)
			Color = *Line.m_CustomColor;
		else if(Line.m_ClientId == SERVER_MSG)
			Color = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageSystemColor));
		else if(Line.m_ClientId == CLIENT_MSG)
			Color = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageClientColor));
		else if(Line.m_Highlighted)
			Color = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageHighlightColor));
		else if(Line.m_Team)
			Color = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageTeamColor));
		else // regular message
			Color = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClMessageColor));
		TextRender()->TextColor(Color);

		Line.m_CollectPart = 2;
		CTextCursor AppendCursor = LineCursor;
		AppendCursor.m_LongestLineWidth = 0.0f;
		if(!IsScoreBoardOpen && !g_Config.m_ClChatOld)
		{
			AppendCursor.m_StartX = LineCursor.m_X;
			AppendCursor.m_LineWidth -= LineCursor.m_LongestLineWidth;
		}

		if(pTranslatedText)
		{
			TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, pTranslatedText);
			if(pTranslatedLanguage)
			{
				ColorRGBA ColorLang = Color;
				ColorLang.r *= 0.8f;
				ColorLang.g *= 0.8f;
				ColorLang.b *= 0.8f;
				TextRender()->TextColor(ColorLang);
				TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, " [");
				TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, pTranslatedLanguage);
				TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, "]");
			}
			ColorRGBA ColorSub = Color;
			ColorSub.r *= 0.7f;
			ColorSub.g *= 0.7f;
			ColorSub.b *= 0.7f;
			TextRender()->TextColor(ColorSub);
			TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, "\n");
			AppendCursor.m_FontSize *= 0.8f;
			TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, pText);
			AppendCursor.m_FontSize /= 0.8f;
			TextRender()->TextColor(Color);
		}
		else if(pTranslatedError)
		{
			TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, pText);
			ColorRGBA ColorSub = Color;
			ColorSub.r = 0.7f;
			ColorSub.g = 0.6f;
			ColorSub.b = 0.6f;
			TextRender()->TextColor(ColorSub);
			TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, "\n");
			AppendCursor.m_FontSize *= 0.8f;
			TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, pTranslatedError);
			AppendCursor.m_FontSize /= 0.8f;
			TextRender()->TextColor(Color);
		}
		else
		{
			ColoredParts.AddSplitsToCursor(AppendCursor);
			TextRender()->CreateOrAppendTextContainer(Line.m_TextContainerIndex, &AppendCursor, pText);
			AppendCursor.m_vColorSplits.clear();
		}

		if(!g_Config.m_ClChatOld && (Line.m_aText[0] != '\0' || Line.m_aName[0] != '\0'))
		{
			float FullWidth = RealMsgPaddingX * 1.5f;
			if(!IsScoreBoardOpen && !g_Config.m_ClChatOld)
			{
				FullWidth += LineCursor.m_LongestLineWidth + AppendCursor.m_LongestLineWidth;
			}
			else
			{
				FullWidth += std::max(LineCursor.m_LongestLineWidth, AppendCursor.m_LongestLineWidth);
			}
			Graphics()->SetColor(1, 1, 1, 1);
			Line.m_QuadContainerIndex = Graphics()->CreateRectQuadContainer(Begin, y, FullWidth, Line.m_aYOffset[OffsetType], MessageRounding(), IGraphics::CORNER_ALL);
		}

		TextRender()->SetRenderFlags(CurRenderFlags);
		if(Line.m_TextContainerIndex.Valid())
			TextRender()->UploadTextContainer(Line.m_TextContainerIndex);
	}

	TextRender()->TextColor(TextRender()->DefaultTextColor());
}

void CChat::OnRender()
{
	m_TranslateButtonRectValid = false;
	m_TranslateHoverLine = -1;
	for(auto &Line : m_aLines) Line.m_Visible = false;
	if(!IsActive() || GameClient()->m_Menus.IsActive()) ResetHistoryInteraction();
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;

	// send pending chat messages
	if(m_PendingChatCounter > 0 && m_LastChatSend + time_freq() < time())
	{
		CHistoryEntry *pEntry = m_History.Last();
		for(int i = m_PendingChatCounter - 1; pEntry; --i, pEntry = m_History.Prev(pEntry))
		{
			if(i == 0)
			{
				SendChat(pEntry->m_Team, pEntry->m_aText);
				break;
			}
		}
		--m_PendingChatCounter;
	}

	const float Height = 300.0f;
	const float Width = Height * Graphics()->ScreenAspect();
	Graphics()->MapScreenToSize(Width, Height);
	AxionHud::CScope Layout(Graphics(), AxionHud::CHAT);

	float x = 5.0f;

	// TClient
	float y = 300.0f - (20.0f * FontSize() / 6.0f + (!g_Config.m_AxNewHud && g_Config.m_TcStatusBar ? g_Config.m_TcStatusBarHeight : 0.0f));
	// float y = 300.0f - 20.0f * FontSize() / 6.0f;

	if(IsActive())
		AxionHud::Record(AxionHud::CHAT, {x, y, std::min<float>(g_Config.m_ClChatWidth, Width - x), FontSize() * 2}, Width, Height);
	float ScaledFontSize = FontSize() * (8.0f / 6.0f);
	if(m_SearchActive)
	{
		if(Client()->State() == IClient::STATE_DEMOPLAYBACK && GameClient()->m_Menus.IsActive())
			y = std::min(y, 250.0f);
		CTextCursor SearchCursor;
		SearchCursor.SetPosition(vec2(x, y));
		SearchCursor.m_FontSize = ScaledFontSize;
		TextRender()->TextEx(&SearchCursor, Localize("Search"));
		TextRender()->TextEx(&SearchCursor, ": ");
		const CUIRect Field = {SearchCursor.m_X, y, std::max(0.0f, Width - SearchCursor.m_X - 5), ScaledFontSize};
		m_SearchInput.Activate(EInputPriority::CHAT);
		m_SearchInput.Render(&Field, ScaledFontSize, TEXTALIGN_TL, true, Field.w, 0.0f);
	}
	else if(m_Mode != MODE_NONE)
	{
		// render chat input
		CTextCursor InputCursor;
		InputCursor.SetPosition(vec2(x, y));
		InputCursor.m_FontSize = ScaledFontSize;
		InputCursor.m_LineWidth = Width - 190.0f;

		// TClient
		InputCursor.m_LineWidth = std::max(Width - 190.0f, 190.0f);

		m_AxionTargetRect = {};
		if(AxionTargetAvailable())
		{
			const bool SendToAxion = g_Config.m_AxNetworkWriteAxion != 0;
			const float ToggleHeight = ScaledFontSize * 1.55f;
			const float SegmentWidth = std::max(ScaledFontSize * 3.8f,
				TextRender()->TextWidth(ScaledFontSize, Localize("Chat")) + ScaledFontSize);
			const float ToggleWidth = SegmentWidth * 2.0f;
			m_AxionTargetRect = {x, y - (ToggleHeight - ScaledFontSize) * 0.5f, ToggleWidth, ToggleHeight};
			AxionUi::Surface(m_AxionTargetRect, AxionUi::Background.WithAlpha(0.88f), IGraphics::CORNER_ALL, 3.0f);
			m_AxionTargetSlide = AxionUi::Animate(m_AxionTargetSlide, SendToAxion ? 1.0f : 0.0f,
				Client()->RenderFrameTime(), !g_Config.m_AxReduceMotion);
			CUIRect Selection = {x + SegmentWidth * m_AxionTargetSlide + 1.1f,
				m_AxionTargetRect.y + 1.1f, SegmentWidth - 2.2f, ToggleHeight - 2.2f};
			Selection.Draw(AxionUi::Active, IGraphics::CORNER_ALL, 2.2f);
			CUIRect Chat, Axion;
			m_AxionTargetRect.VSplitMid(&Chat, &Axion);
			const char *pChat = Localize("Chat");
			const float TextSize = ScaledFontSize * 0.91f;
			TextRender()->TextColor(1, 1, 1, 1.0f - m_AxionTargetSlide * 0.24f);
			TextRender()->Text(Chat.x + (Chat.w - TextRender()->TextWidth(TextSize, pChat)) * 0.5f, y, TextSize, pChat);
			TextRender()->TextColor(TextRender()->DefaultTextColor());
			AxionUi::Logo(Graphics(), g_pData->m_aImages[IMAGE_BANNER].m_Id, Axion, 0.5f,
				0.76f + 0.24f * m_AxionTargetSlide, true);
			InputCursor.SetPosition(vec2(x + ToggleWidth + ScaledFontSize * 0.55f, y));
			if(SendToAxion)
				GameClient()->m_AxionNetwork.Search("", 0);
		}
		else if(m_Mode == MODE_ALL)
			TextRender()->TextEx(&InputCursor, Localize("All"));
		else if(m_Mode == MODE_TEAM)
			TextRender()->TextEx(&InputCursor, Localize("Team"));
		else
			TextRender()->TextEx(&InputCursor, Localize("Chat"));

		if(!AxionTargetAvailable())
			TextRender()->TextEx(&InputCursor, ": ");

		const float MessageMaxWidth = InputCursor.m_LineWidth - (InputCursor.m_X - InputCursor.m_StartX);
		const CUIRect ClippingRect = {InputCursor.m_X, InputCursor.m_Y, MessageMaxWidth, 2.25f * InputCursor.m_FontSize};
		const float XScale = Graphics()->ScreenWidth() / Width;
		const float YScale = Graphics()->ScreenHeight() / Height;
		Graphics()->ClipEnable((int)(ClippingRect.x * XScale), (int)(ClippingRect.y * YScale), (int)(ClippingRect.w * XScale), (int)(ClippingRect.h * YScale));

		float ScrollOffset = m_Input.GetScrollOffset();
		float ScrollOffsetChange = m_Input.GetScrollOffsetChange();

		if(!Ui()->IsPopupOpen(&m_TranslateSettingsPopupId))
			m_Input.Activate(EInputPriority::CHAT);
		const CUIRect InputCursorRect = {InputCursor.m_X, InputCursor.m_Y - ScrollOffset, 0.0f, 0.0f};
		const bool WasChanged = m_Input.WasChanged();
		const bool WasCursorChanged = m_Input.WasCursorChanged();
		const bool Changed = WasChanged || WasCursorChanged;
		const STextBoundingBox BoundingBox = m_Input.Render(&InputCursorRect, InputCursor.m_FontSize, TEXTALIGN_TL, Changed, MessageMaxWidth, 0.0f);

		Graphics()->ClipDisable();
		const float ButtonSize = std::max(12.0f, ScaledFontSize * 1.75f);
		m_TranslateButtonRect = {std::min(ClippingRect.x + ClippingRect.w + 4.0f, Width - ButtonSize), InputCursor.m_Y, ButtonSize, ButtonSize};
		const vec2 ChatOffset = AxionHud::Offset(AxionHud::CHAT, Width, Height);
		const float UiScale = Ui()->Screen()->h / Height;
		m_TranslateButtonUiRect = {(m_TranslateButtonRect.x + ChatOffset.x) * UiScale, (m_TranslateButtonRect.y + ChatOffset.y) * UiScale,
			ButtonSize * UiScale, ButtonSize * UiScale};
		m_TranslateButtonRectValid = true;
		const auto ChatScreen = Graphics()->GetScreen();
		Ui()->MapScreen();
		RenderTranslateSettingsButton(m_TranslateButtonUiRect);
		Graphics()->MapScreen(ChatScreen);

		// Scroll up or down to keep the caret inside the clipping rect
		const float CaretPositionY = m_Input.GetCaretPosition().y - ScrollOffsetChange;
		if(CaretPositionY < ClippingRect.y)
			ScrollOffsetChange -= ClippingRect.y - CaretPositionY;
		else if(CaretPositionY + InputCursor.m_FontSize > ClippingRect.y + ClippingRect.h)
			ScrollOffsetChange += CaretPositionY + InputCursor.m_FontSize - (ClippingRect.y + ClippingRect.h);

		Ui()->DoSmoothScrollLogic(&ScrollOffset, &ScrollOffsetChange, ClippingRect.h, BoundingBox.m_H);

		m_Input.SetScrollOffset(ScrollOffset);
		m_Input.SetScrollOffsetChange(ScrollOffsetChange);

		// Autocompletion hint
		if(m_Input.GetString()[0] == '/' && m_Input.GetString()[1] != '\0' && !m_vServerCommands.empty())
		{
			for(const auto &Command : m_vServerCommands)
			{
				if(str_startswith_nocase(Command.m_aName, m_Input.GetString() + 1))
				{
					InputCursor.m_X = InputCursor.m_X + TextRender()->TextWidth(InputCursor.m_FontSize, m_Input.GetString(), -1, InputCursor.m_LineWidth);
					InputCursor.m_Y = m_Input.GetCaretPosition().y;
					TextRender()->TextColor(1.0f, 1.0f, 1.0f, 0.5f);
					TextRender()->TextEx(&InputCursor, Command.m_aName + str_length(m_Input.GetString() + 1));
					TextRender()->TextColor(TextRender()->DefaultTextColor());
					break;
				}
			}
		}
	}

#if defined(CONF_VIDEORECORDER)
	if(!m_SearchActive && !((g_Config.m_ClShowChat && !IVideo::Current()) || (g_Config.m_ClVideoShowChat && IVideo::Current())))
#else
	if(!m_SearchActive && !g_Config.m_ClShowChat)
#endif
		return;

	y -= ScaledFontSize;

	OnPrepareLines(y);

	bool IsScoreBoardOpen = GameClient()->m_Scoreboard.IsActive() && (Graphics()->ScreenAspect() > 1.7f); // only assume scoreboard when screen ratio is widescreen(something around 16:9)

	int64_t Now = time();
	float HeightLimit = IsScoreBoardOpen ? 180.0f : (m_PrevShowChat ? 50.0f : 200.0f);
	int OffsetType = IsScoreBoardOpen ? 1 : 0;

	float RealMsgPaddingX = MessagePaddingX();
	float RealMsgPaddingY = MessagePaddingY();

	if(g_Config.m_ClChatOld)
	{
		RealMsgPaddingX = 0;
		RealMsgPaddingY = 0;
	}

	for(int i = m_HistoryScroll; i < MAX_LINES; i++)
	{
		const int LineIndex = ((m_CurrentLine - i) + MAX_LINES) % MAX_LINES;
		CLine &Line = m_aLines[LineIndex];
		if(!Line.m_Initialized)
			break;
		if(Now > Line.m_Time + 16 * time_freq() && !m_PrevShowChat)
			break;
		if(!MatchesHistorySearch(Line))
			continue;

		y -= Line.m_aYOffset[OffsetType];

		// cut off if msgs waste too much space
		if(y < HeightLimit)
			break;

		float Blend = Now > Line.m_Time + 14 * time_freq() && !m_PrevShowChat ? 1.0f - (Now - Line.m_Time - 14 * time_freq()) / (2.0f * time_freq()) : 1.0f;

		if(!m_SearchActive && g_Config.m_AxTranslateMessageButton && IsActive() && !GameClient()->m_Menus.IsActive() &&
			Line.m_ClientId >= 0 && Line.m_aName[0] && Line.m_aText[0] &&
			Line.m_ClientId != GameClient()->m_aLocalIds[0] && Line.m_ClientId != GameClient()->m_aLocalIds[1])
		{
			const float Size = ScaledFontSize * 1.4f;
			const float ChatWidth = IsScoreBoardOpen ? std::max(85.0f, ScaledFontSize * 85.0f / 6.0f) : g_Config.m_ClChatWidth;
			const CUIRect Button = {x + ChatWidth + 2.0f, y, Size, Size};
			const bool Hover = Button.Inside(HistoryMouse());
			if(Hover)
				m_TranslateHoverLine = LineIndex;
			TextRender()->SetFontPreset(EFontPreset::ICON_FONT);
			TextRender()->TextColor(1, 1, 1, Blend * (Hover ? 1.0f : 0.55f));
			TextRender()->Text(Button.x, Button.y, ScaledFontSize, FontIcon::EARTH_AMERICAS);
			TextRender()->SetFontPreset(EFontPreset::DEFAULT_FONT);
			TextRender()->TextColor(TextRender()->DefaultTextColor());
		}

		// Draw backgrounds for messages in one batch
		if(!g_Config.m_ClChatOld)
		{
			Graphics()->TextureClear();
			if(Line.m_QuadContainerIndex != -1)
			{
				Graphics()->SetColor(color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClChatBackgroundColor, true)).WithMultipliedAlpha(Blend));
				Graphics()->RenderQuadContainerEx(Line.m_QuadContainerIndex, 0, -1, 0, ((y + RealMsgPaddingY / 2.0f) - Line.m_TextYOffset));
			}
		}

		if(Line.m_TextContainerIndex.Valid())
		{
			if(!g_Config.m_ClChatOld && Line.m_pManagedTeeRenderInfo != nullptr)
			{
				CTeeRenderInfo &TeeRenderInfo = Line.m_pManagedTeeRenderInfo->TeeRenderInfo();
				const int TeeSize = MessageTeeSize();
				TeeRenderInfo.m_Size = TeeSize;

				float RowHeight = FontSize() + RealMsgPaddingY;
				float OffsetTeeY = TeeSize / 2.0f;
				float FullHeightMinusTee = RowHeight - TeeSize;

				const CAnimState *pIdleState = CAnimState::GetIdle();
				vec2 OffsetToMid;
				CRenderTools::GetRenderTeeOffsetToRenderedTee(pIdleState, &TeeRenderInfo, OffsetToMid);
				vec2 TeeRenderPos(x + (RealMsgPaddingX + TeeSize) / 2.0f, y + OffsetTeeY + FullHeightMinusTee / 2.0f + OffsetToMid.y);
				RenderTools()->RenderTee(pIdleState, &TeeRenderInfo, EMOTE_NORMAL, vec2(1, 0.1f), TeeRenderPos, Blend);
			}

			if(Line.m_Axion)
				GameClient()->m_AxionNetwork.DrawBadge(x + RealMsgPaddingX, y + RealMsgPaddingY / 2.0f, FontSize(), Blend);
			const ColorRGBA TextColor = TextRender()->DefaultTextColor().WithMultipliedAlpha(Blend);
			const ColorRGBA TextOutlineColor = TextRender()->DefaultTextOutlineColor().WithMultipliedAlpha(Blend);
			Line.m_Visible = true;
			Line.m_VisibleOffset = (y + RealMsgPaddingY / 2.0f) - Line.m_TextYOffset;
			const auto Box = TextRender()->GetBoundingBoxTextContainer(Line.m_TextContainerIndex);
			AxionHud::Record(AxionHud::CHAT, {x, y, std::max(Box.Right() - x + RealMsgPaddingX, FontSize()), Line.m_aYOffset[OffsetType]}, Width, Height);
			RenderHistorySelection(Line);
			TextRender()->RenderTextContainer(Line.m_TextContainerIndex, TextColor, TextOutlineColor, 0, Line.m_VisibleOffset);
		}
	}
	RenderHistoryMenu();
	if(IsActive() && !GameClient()->m_Menus.IsActive() && Ui()->IsPopupOpen(&m_TranslateSettingsPopupId))
	{
		const auto ChatScreen = Graphics()->GetScreen();
		Ui()->StartCheck();
		Ui()->Update();
		Ui()->MapScreen();
		Ui()->RenderPopupMenus();
		Ui()->FinishCheck();
		Graphics()->MapScreen(ChatScreen);
	}
}

void CChat::EnsureCoherentFontSize() const
{
	// Adjust font size based on width
	if(g_Config.m_ClChatWidth / (float)g_Config.m_ClChatFontSize >= CHAT_FONTSIZE_WIDTH_RATIO)
		return;

	// We want to keep a ration between font size and font width so that we don't have a weird rendering
	g_Config.m_ClChatFontSize = g_Config.m_ClChatWidth / CHAT_FONTSIZE_WIDTH_RATIO;
}

void CChat::EnsureCoherentWidth() const
{
	// Adjust width based on font size
	if(g_Config.m_ClChatWidth / (float)g_Config.m_ClChatFontSize >= CHAT_FONTSIZE_WIDTH_RATIO)
		return;

	// We want to keep a ration between font size and font width so that we don't have a weird rendering
	g_Config.m_ClChatWidth = CHAT_FONTSIZE_WIDTH_RATIO * g_Config.m_ClChatFontSize;
}

// ----- send functions -----

void CChat::SendChat(int Team, const char *pLine)
{
	if(GameClient()->m_FastPractice.ConsumePracticeChatCommand(Team, pLine))
		return;
	// don't send empty messages
	if(*str_utf8_skip_whitespaces(pLine) == '\0')
		return;

	m_LastChatSend = time();

	if(GameClient()->Client()->IsSixup())
	{
		protocol7::CNetMsg_Cl_Say Msg7;
		Msg7.m_Mode = Team == 1 ? protocol7::CHAT_TEAM : protocol7::CHAT_ALL;
		Msg7.m_Target = -1;
		Msg7.m_pMessage = pLine;
		Client()->SendPackMsgActive(&Msg7, MSGFLAG_VITAL, true);
		return;
	}

	// send chat message
	CNetMsg_Cl_Say Msg;
	Msg.m_Team = Team;
	Msg.m_pMessage = pLine;
	Client()->SendPackMsgActive(&Msg, MSGFLAG_VITAL);
}

void CChat::SendChatQueued(const char *pLine)
{
	SendTranslatedChatQueued(m_Mode == MODE_ALL ? 0 : 1, pLine);
}

void CChat::SendTranslatedChatQueued(int Team, const char *pLine)
{
	if(!pLine || str_length(pLine) < 1)
		return;

	bool AddEntry = false;

	if(m_LastChatSend + time_freq() < time())
	{
		SendChat(Team, pLine);
		AddEntry = true;
	}
	else if(m_PendingChatCounter < 3)
	{
		++m_PendingChatCounter;
		AddEntry = true;
	}

	if(AddEntry)
	{
		const int Length = str_length(pLine);
		CHistoryEntry *pEntry = m_History.Allocate(sizeof(CHistoryEntry) + Length);
		pEntry->m_Team = Team;
		str_copy(pEntry->m_aText, pLine, Length + 1);
	}
}

// Chat history hit geometry is collected only when its existing text cache is built.
void CChat::CollectHistoryGlyph(void *pData, int Codepoint, const STextBoundingBox &Rect)
{
	auto &Line = *static_cast<CLine *>(pData);
	char aUtf8[4];
	const int Size = str_utf8_encode(aUtf8, Codepoint);
	if(Size <= 0)
		return;
	const int Start = Line.m_SelectableText.size();
	Line.m_SelectableText.append(aUtf8, Size);
	Line.m_vGlyphs.push_back({{Rect.m_X, Rect.m_Y, Rect.m_W, Rect.m_H}, Start, Start + Size, Codepoint, Line.m_CollectPart});
}
vec2 CChat::HistoryMouse() const
{
	const vec2 Canvas(300 * Graphics()->ScreenAspect(), 300);
	return AxionCursorForCanvas(Ui()->UpdatedMousePos(), vec2(Graphics()->WindowWidth(), Graphics()->WindowHeight()), Canvas) - AxionHud::Offset(AxionHud::CHAT, Canvas.x, Canvas.y);
}
void CChat::ToggleDemoChatSearch()
{
	if(Client()->State() == IClient::STATE_DEMOPLAYBACK)
		SetHistorySearch(!m_SearchActive);
}

void CChat::SetHistorySearch(bool Active)
{
	if(m_SearchActive == Active)
		return;
	m_SearchActive = Active;
	m_HistoryScroll = 0;
	ResetHistoryInteraction();
	if(Active)
	{
		m_Input.Deactivate();
		m_SearchInput.Clear();
		m_SearchInput.Activate(EInputPriority::CHAT);
	}
	else
		m_SearchInput.Deactivate();
}

bool CChat::MatchesHistorySearch(const CLine &Line) const
{
	if(!m_SearchActive || m_SearchInput.IsEmpty())
		return true;
	const char *pQuery = m_SearchInput.GetString();
	return str_utf8_find_nocase(Line.m_aName, pQuery) || str_utf8_find_nocase(Line.m_aText, pQuery);
}

void CChat::ResetHistoryInteraction()
{
	m_SelectedLine = -1;
	m_SelectionAnchor = m_SelectionEnd = 0;
	m_HistoryDragging = false;
	m_HistoryMenu = 0;
}
void CChat::CopyHistorySelection()
{
	if(m_SelectedLine < 0)
		return;
	const auto &Line = m_aLines[m_SelectedLine];
	if(Line.m_Time != m_SelectedTime)
	{
		ResetHistoryInteraction();
		return;
	}
	const int Begin = std::min(m_SelectionAnchor, m_SelectionEnd), End = std::max(m_SelectionAnchor, m_SelectionEnd);
	if(Begin < End && End <= (int)Line.m_SelectableText.size())
		Input()->SetClipboardText(Line.m_SelectableText.substr(Begin, End - Begin).c_str());
}
bool CChat::HistoryInput(const IInput::CEvent &Event)
{
	if(GameClient()->m_Menus.IsActive())
	{
		ResetHistoryInteraction();
		return false;
	}
	const vec2 Mouse = HistoryMouse();
	const bool Press = Event.m_Flags & IInput::FLAG_PRESS;
	if(Press && Event.m_Key == KEY_MOUSE_1 && g_Config.m_AxTranslateMessageButton && m_TranslateHoverLine >= 0)
	{
		GameClient()->m_Translate.TranslateMessage(m_aLines[m_TranslateHoverLine]);
		return true;
	}
	if(m_HistoryMenu)
	{
		if(Press && Event.m_Key == KEY_ESCAPE)
		{
			m_HistoryMenu = 0;
			return true;
		}
		const bool MenuEnter = Event.m_Key == KEY_RETURN || Event.m_Key == KEY_KP_ENTER;
		if(Event.m_Key == KEY_MOUSE_1 || MenuEnter)
		{
			if(Press)
			{
				if(MenuEnter || m_HistoryMenuRect.Inside(Mouse))
				{
					if(m_HistoryMenu == 1)
						CopyHistorySelection();
					else
					{
						const std::string Prefix = std::string(m_aHistoryReply) + ": ";
						if(const auto Reply = AxionChatReply(m_aHistoryReply, m_Input.GetString(), m_LastReplyPrefix, MAX_CHAT_LENGTH))
						{
							m_Input.Set(Reply->c_str());
							m_LastReplyPrefix = Prefix;
						}
						if(str_startswith(m_Input.GetString(), Prefix.c_str()))
							m_Input.SetCursorOffset(Prefix.size());
						m_Input.SelectNothing();
						m_Input.Activate(EInputPriority::CHAT);
					}
				}
				m_HistoryMenu = 0;
			}
			return true;
		}
		if(Event.m_Key != KEY_MOUSE_2 && Press)
			m_HistoryMenu = 0;
	}
	if(Press && Event.m_Key == KEY_C && Input()->ModifierIsPressed() && m_SelectedLine >= 0 && m_SelectionAnchor != m_SelectionEnd)
	{
		CopyHistorySelection();
		return true;
	}
	if(Press && (Event.m_Key == KEY_MOUSE_WHEEL_UP || Event.m_Key == KEY_MOUSE_WHEEL_DOWN))
	{
		if(m_SearchActive && !m_SearchInput.IsEmpty())
		{
			const int Direction = Event.m_Key == KEY_MOUSE_WHEEL_UP ? 1 : -1;
			for(int i = m_HistoryScroll + Direction; i >= 0 && i < MAX_LINES; i += Direction)
			{
				const CLine &Line = m_aLines[(m_CurrentLine - i + MAX_LINES) % MAX_LINES];
				if(!Line.m_Initialized)
					break;
				if(MatchesHistorySearch(Line))
				{
					m_HistoryScroll = i;
					break;
				}
			}
			return true;
		}
		int Count = 0;
		for(const auto &Line : m_aLines)
			Count += Line.m_Initialized;
		m_HistoryScroll = std::clamp(m_HistoryScroll + (Event.m_Key == KEY_MOUSE_WHEEL_UP ? 2 : -2), 0, std::max(0, Count - 1));
		m_HistoryMenu = 0;
		m_HistoryDragging = false;
		return true;
	}
	int HitLine = -1, HitGlyph = -1;
	for(int i = 0; i < MAX_LINES; ++i)
	{
		const auto &Line = m_aLines[i];
		if(!Line.m_Visible)
			continue;
		for(int j = 0; j < (int)Line.m_vGlyphs.size(); ++j)
		{
			CUIRect Rect = Line.m_vGlyphs[j].m_Rect;
			Rect.y += Line.m_VisibleOffset;
			if(Rect.w > 0 && Rect.Inside(Mouse))
			{
				HitLine = i;
				HitGlyph = j;
				break;
			}
		}
		if(HitLine >= 0)
			break;
	}
	if(Press && Event.m_Key == KEY_MOUSE_2)
	{
		m_HistoryMenu = 0;
		if(HitLine >= 0)
		{
			if(Input()->ShiftIsPressed())
			{
				GameClient()->m_Translate.TranslateMessage(m_aLines[HitLine]);
				return true;
			}
			const auto &Line = m_aLines[HitLine];
			const auto &Glyph = Line.m_vGlyphs[HitGlyph];
			const int Begin = std::min(m_SelectionAnchor, m_SelectionEnd), End = std::max(m_SelectionAnchor, m_SelectionEnd);
			if(HitLine == m_SelectedLine && Line.m_Time == m_SelectedTime && Glyph.m_Start < End && Glyph.m_End > Begin)
				m_HistoryMenu = 1;
			else if(Glyph.m_Part == 1 && Line.m_aReplyName[0])
			{
				m_HistoryMenu = 2;
				str_copy(m_aHistoryReply, Line.m_aReplyName);
			}
			if(m_HistoryMenu)
			{
				const float W = 300 * Graphics()->ScreenAspect();
				const auto Origin = -AxionHud::Offset(AxionHud::CHAT, W, 300);
				const float Height = m_HistoryMenu == 2 ? 8.0f : 16.0f;
				m_HistoryMenuRect = {std::clamp(Mouse.x, Origin.x, Origin.x + W - 62), std::clamp(Mouse.y, Origin.y, Origin.y + 300 - Height), 62, Height};
			}
		}
		return true;
	}
	if(Event.m_Key == KEY_MOUSE_1)
	{
		if(Press)
		{
			if(HitLine < 0)
			{
				ResetHistoryInteraction();
				return false;
			}
			const auto &Line = m_aLines[HitLine];
			const auto &Glyph = Line.m_vGlyphs[HitGlyph];
			static vec2 s_LastClickMouse;
			const bool Double = HitLine == m_SelectedLine && time() - m_LastHistoryClick < time_freq() * 0.3f && distance(Mouse, s_LastClickMouse) < FontSize();
			s_LastClickMouse = Mouse;
			m_SelectedLine = HitLine;
			m_SelectedTime = Line.m_Time;
			m_SelectionAnchor = m_SelectionEnd = Mouse.x > Glyph.m_Rect.x + Glyph.m_Rect.w / 2 ? Glyph.m_End : Glyph.m_Start;
			m_HistoryDragging = true;
			m_LastHistoryClick = time();
			if(Double)
			{
				const auto Boundary = [](int C) { return str_utf8_isspace(C) || C == 0 || C == '.' || C == ',' || C == ':' || C == ';' || C == '!' || C == '?' || C == '(' || C == ')' || C == '[' || C == ']' || C == '{' || C == '}'; };
				int First = HitGlyph, Last = HitGlyph;
				while(First > 0 && Line.m_vGlyphs[First - 1].m_Part == Glyph.m_Part && !Boundary(Line.m_vGlyphs[First - 1].m_Codepoint))
					--First;
				while(Last + 1 < (int)Line.m_vGlyphs.size() && Line.m_vGlyphs[Last + 1].m_Part == Glyph.m_Part && !Boundary(Line.m_vGlyphs[Last + 1].m_Codepoint))
					++Last;
				m_SelectionAnchor = Line.m_vGlyphs[First].m_Start;
				m_SelectionEnd = Line.m_vGlyphs[Last].m_End;
				m_HistoryDragging = false;
			}
			return true;
		}
		if(Event.m_Flags & IInput::FLAG_RELEASE)
		{
			const bool Was = m_HistoryDragging;
			if(Was)
				UpdateHistoryDrag();
			m_HistoryDragging = false;
			return Was;
		}
	}
	return false;
}
void CChat::RenderHistorySelection(CLine &Line)
{
	if(!IsActive() || m_SelectedLine < 0 || &Line != &m_aLines[m_SelectedLine])
		return;
	if(Line.m_Time != m_SelectedTime)
	{
		ResetHistoryInteraction();
		return;
	}
	if(m_HistoryDragging)
		UpdateHistoryDrag();
	const int Begin = std::min(m_SelectionAnchor, m_SelectionEnd), End = std::max(m_SelectionAnchor, m_SelectionEnd);
	Graphics()->TextureClear();
	Graphics()->QuadsBegin();
	Graphics()->SetColor(0.4f, 0.5f, 0.65f, 0.3f);
	for(const auto &Glyph : Line.m_vGlyphs)
		if(Glyph.m_Start < End && Glyph.m_End > Begin && Glyph.m_Rect.w > 0)
		{
			const auto &R = Glyph.m_Rect;
			IGraphics::CQuadItem Quad(R.x, R.y + Line.m_VisibleOffset, R.w, R.h);
			Graphics()->QuadsDrawTL(&Quad, 1);
		}
	Graphics()->QuadsEnd();
	Graphics()->SetColor(1, 1, 1, 1);
}
void CChat::RenderHistoryMenu()
{
	if(!m_HistoryMenu || !IsActive())
		return;
	m_HistoryMenuRect.Draw(ColorRGBA(0.35f, 0.37f, 0.4f, 1), IGraphics::CORNER_ALL, 2);
	CUIRect Inner;
	m_HistoryMenuRect.Margin(0.4f, &Inner);
	Inner.Draw(ColorRGBA(0.07f, 0.075f, 0.085f, 1), IGraphics::CORNER_ALL, 1.6f);
	if(Inner.Inside(HistoryMouse()))
		Inner.Draw(ColorRGBA(1, 1, 1, 0.08f), IGraphics::CORNER_ALL, 1.6f);
	const auto Color = TextRender()->GetTextColor();
	TextRender()->TextColor(0.95f, 0.95f, 0.95f, 1);
	Ui()->DoLabel(&Inner, m_HistoryMenu == 1 ? Localize("Copy") : Localize("Reply"), m_HistoryMenu == 2 ? 5.5f : 7.0f, TEXTALIGN_MC);
	TextRender()->TextColor(Color);
}

void CChat::UpdateHistoryDrag()
{
	if(m_SelectedLine < 0)
		return;
	const auto &Line = m_aLines[m_SelectedLine];
	if(m_HistoryDragging)
	{
		const auto Mouse = HistoryMouse();
		float BestY = 1e30f, BestX = 1e30f;
		for(const auto &Glyph : Line.m_vGlyphs)
		{
			const auto &R = Glyph.m_Rect;
			if(R.w <= 0)
				continue;
			const float Dy = std::max(std::max(R.y + Line.m_VisibleOffset - Mouse.y, Mouse.y - (R.y + Line.m_VisibleOffset + R.h)), 0.0f);
			const float Dx = std::max(std::max(R.x - Mouse.x, Mouse.x - (R.x + R.w)), 0.0f);
			if(Dy < BestY || (Dy == BestY && Dx < BestX))
			{
				BestY = Dy;
				BestX = Dx;
				m_SelectionEnd = Mouse.x > R.x + R.w / 2 ? Glyph.m_End : Glyph.m_Start;
			}
		}
	}
}
