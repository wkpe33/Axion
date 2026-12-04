#include <game/client/components/axion_theme.h>

#include <gtest/gtest.h>

TEST(AxionTheme, PaletteContrastAndReducedMotion)
{
	const CConfig Saved = g_Config;
	const auto Dark = AxionThemePalette(0);
	const auto Light = AxionThemePalette(1);
	EXPECT_LT(Dark.m_Background.r, 0.1f);
	EXPECT_GT(Dark.m_Text.r, 0.9f);
	EXPECT_GT(Light.m_Background.r, 0.9f);
	EXPECT_LT(Light.m_Text.r, 0.2f);
	g_Config.m_AxReduceMotion = 0;
	const float Full = AxionTransition(0.02f);
	const float Half = AxionTransition(0.01f);
	EXPECT_NEAR(Full, 1 - (1 - Half) * (1 - Half), 0.00001f);
	g_Config.m_AxReduceMotion = 1;
	EXPECT_FLOAT_EQ(AxionTransition(0.001f), 1);
	g_Config = Saved;
}
