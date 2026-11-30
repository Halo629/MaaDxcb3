#include "common/Reco.h"
#include "common/Comm.h"

void registerCustomBattle(MaaResource* res, void* user_data);
void registerCustomFerdinand(MaaResource* res, void* user_data);
void registerCustomGuild(MaaResource* res, void* user_data);
void registerCustomSoulTomb(MaaResource* res, void* user_data);
void registerCustomServer(MaaResource* res, void* user_data);
void registerCustomMonsterSoulUpgrade(MaaResource* res, void* user_data);
void registerCustomShadowMirror(MaaResource* res, void* user_data);
void registerCustomCelestialIsle(MaaResource* res, void* user_data);
void registerCustomRecipe(MaaResource* res, void* user_data);
void registerCustomFoodFestival(MaaResource* res, void* user_data);
void registerCustomEndlessWealthIsle(MaaResource* res, void* user_data);
void registerCustomHuntingGroundFeast(MaaResource* res, void* user_data);
void registerCustomArcaneCell(MaaResource* res, void* user_data);
void registerCustomTreasureSage(MaaResource* res, void* user_data);
void registerCustomWeeklySchedule(MaaResource* res, void* user_data);
void registerCustomSteward(MaaResource* res, void* user_data);
void registerCustomDarkSecretTreasure(MaaResource* res, void* user_data);
void registerCustomBattleTimeTest(MaaResource* res, void* user_data);
void registerCustomGreatMarshExpedition(MaaResource* res, void* user_data);
void registerCustomExpressionRecognition(MaaResource* res, void* user_data);
void registerCustomRedeemCode(MaaResource* res, void* user_data);
void registerCustomRuneUpgrade(MaaResource* res, void* user_data);
void registerCustomSilverFarm(MaaResource* res, void* user_data);

void registerAllCustomRecognition(MaaResource* res, void* user_data)
{
    registerCustomBattle(res, user_data);
    registerCustomFerdinand(res, user_data);
    registerCustomGuild(res, user_data);
    registerCustomSoulTomb(res, user_data);
    registerCustomServer(res, user_data);
    registerCustomMonsterSoulUpgrade(res, user_data);
    registerCustomShadowMirror(res, user_data);
    registerCustomCelestialIsle(res, user_data);
    registerCustomRecipe(res, user_data);
    registerCustomFoodFestival(res, user_data);
    registerCustomEndlessWealthIsle(res, user_data);
    registerCustomHuntingGroundFeast(res, user_data);
    registerCustomArcaneCell(res, user_data);
    registerCustomComm(res, user_data);
    registerCustomTreasureSage(res, user_data);
    registerCustomWeeklySchedule(res, user_data);
    registerCustomSteward(res, user_data);
    registerCustomDarkSecretTreasure(res, user_data);
    registerCustomBattleTimeTest(res, user_data);
    registerCustomGreatMarshExpedition(res, user_data);
    registerCustomExpressionRecognition(res, user_data);
    registerCustomRedeemCode(res, user_data);
    registerCustomRuneUpgrade(res, user_data);
    registerCustomSilverFarm(res, user_data);
}
