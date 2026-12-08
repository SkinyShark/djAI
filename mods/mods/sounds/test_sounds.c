/* Host test for mod_sounds pure logic (volume scaling, sound packs, granular toggles). */
#include <stdio.h>
#include <string.h>
#include <assert.h>

#define ODJI_SOUNDS_TEST 1
#include "sounds.c"

int main(void)
{
    /* Legacy 3-state parser */
    assert(snd_parse_mode(NULL) == SND_OFF);
    assert(snd_parse_mode("") == SND_OFF);
    assert(snd_parse_mode("off\n") == SND_OFF);
    assert(snd_parse_mode("ui\n") == SND_UI);
    assert(snd_parse_mode("all\n") == SND_ALL);
    assert(snd_parse_mode("1") == SND_UI);
    assert(snd_parse_mode("2") == SND_ALL);

    /* Granular policy + volume + sound pack parsing */
    snd_policy_t p;
    snd_parse_policy("menu=0\nwarn=1\nodji=1\nvol=60\npack=2\n", &p);
    assert(p.menu_on == 0 && p.warn_on == 1 && p.odji_on == 1);
    assert(p.vol_pct == 60 && p.pack == SND_PACK_CHIME);

    snd_parse_policy("menu=1\nwarn=0\nodji=0\nvol=0\npack=retro\n", &p);
    assert(p.menu_on == 1 && p.warn_on == 0 && p.odji_on == 0);
    assert(p.vol_pct == 0 && p.pack == SND_PACK_RETRO);
    /* vol=0 mutes all sinks & named effects */
    assert(snd_mute_sink_policy(&p, 0) == 1);
    assert(snd_mute_sink_policy(&p, 1) == 1);
    assert(snd_mute_named_policy(&p, "15-MoveFocus.wav") == 1);

    /* Volume duty scaling */
    assert(snd_scale_duty(50, 0) == 0);
    assert(snd_scale_duty(50, 100) == 50);
    assert(snd_scale_duty(50, 50) == 25);
    assert(snd_scale_duty(50, 10) == 5);
    assert(snd_scale_duty(50, 1) == 1);
    assert(snd_scale_duty(50, 20) < snd_scale_duty(50, 60));

    /* Sound profile specs across all 6 packs x 3 action kinds */
    snd_profile_spec_t sp;
    for (int k = 0; k < 3; k++) {
        snd_profile_spec(SND_PACK_STOCK, k, &sp);
        assert(sp.count == 0);
    }
    for (int pack = SND_PACK_TICK; pack < SND_PACK_COUNT; pack++) {
        for (int k = 0; k < 3; k++) {
            snd_profile_spec(pack, k, &sp);
            assert(sp.count >= 1 && sp.count <= 3);
            assert(sp.duty_base >= 1 && sp.duty_base <= 50);
            for (int n = 0; n < sp.count; n++) {
                assert(sp.freq[n] >= 100 && sp.freq[n] <= 10000);
                assert(sp.ms[n] >= 5 && sp.ms[n] <= 100);
            }
        }
    }
    unsigned long f1 = 0, m1 = 0, f2 = 0, m2 = 0;
    assert(snd_profile_tone(SND_PACK_STOCK, 0, &f1, &m1, &f2, &m2) == 0);
    assert(snd_profile_tone(SND_PACK_TICK, 0, &f1, &m1, &f2, &m2) == 1 && f1 == 4600 && m1 == 9);
    assert(snd_profile_tone(SND_PACK_CHIME, 1, &f1, &m1, &f2, &m2) == 2 && f1 == 2093 && f2 == 2637);
    assert(snd_profile_tone(SND_PACK_RETRO, 1, &f1, &m1, &f2, &m2) == 3 && f1 == 1047 && f2 == 1568);
    assert(snd_profile_tone(SND_PACK_STEALTH, 2, &f1, &m1, &f2, &m2) == 1 && f1 == 480);
    assert(snd_profile_tone(SND_PACK_CHIRP, 1, &f1, &m1, &f2, &m2) == 3 && f1 == 2200 && f2 == 3300);
    assert(strcmp(snd_profile_wav(SND_PACK_STOCK, 1), "2-ButtonAndSelectBox.wav") == 0);
    assert(strcmp(snd_profile_wav(SND_PACK_RETRO, 2), "4-Back.wav") == 0);
    assert(strcmp(snd_profile_wav(SND_PACK_CHIRP, 0), "15-MoveFocus.wav") == 0);

    /* UI action-kind & BuzzerManager effect classification */
    assert(snd_ui_sound_kind("15-MoveFocus.wav") == 0);
    assert(snd_ui_sound_kind("/system/etc/audio/2-ButtonAndSelectBox.wav") == 1);
    assert(snd_ui_sound_kind("6-EnterMenu.wav") == 1);
    assert(snd_ui_sound_kind("4-Back.wav") == 2);
    assert(snd_ui_sound_kind("7-ExitMenu.wav") == 2);
    assert(snd_ui_sound_kind("23-WarnDeepSleep.wav") == -1);
    assert(snd_is_ui_sound("15-MoveFocus.wav") == 1);
    assert(snd_is_ui_sound("/system/etc/audio/2-ButtonAndSelectBox.wav") == 1);
    assert(snd_is_ui_sound("23-WarnDeepSleep.wav") == 0);
    assert(snd_is_ui_sound("13-Connected.wav") == 0);
    assert(snd_is_ui_effect("B_DI") == 1);
    assert(snd_is_ui_effect("B_BAT_OVERHEAT") == 0);
    assert(snd_is_ui_effect("B_PAIRING") == 0);
    assert(snd_is_ui_effect(NULL) == 0);

    /* Legacy mute decisions */
    assert(snd_mute_sink(SND_OFF, 0) == 0 && snd_mute_sink(SND_OFF, 1) == 0);
    assert(snd_mute_sink(SND_UI,  0) == 1 && snd_mute_sink(SND_UI,  1) == 0);
    assert(snd_mute_sink(SND_ALL, 0) == 1 && snd_mute_sink(SND_ALL, 1) == 1);
    assert(snd_mute_named(SND_UI, "4-Back.wav") == 1);
    assert(snd_mute_named(SND_UI, "23-WarnDeepSleep.wav") == 0);

    printf("sounds: all checks passed\n");
    return 0;
}
