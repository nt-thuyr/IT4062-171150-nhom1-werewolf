#include "server/game.h"

#include <stdio.h>

#define CHECK(condition)                                                     \
    do                                                                       \
    {                                                                        \
        if (!(condition))                                                    \
        {                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #condition);                                             \
            return false;                                                    \
        }                                                                    \
    } while (0)

static bool init_game(struct game *game, size_t count)
{
    uint32_t ids[PROTOCOL_MAX_PLAYERS];
    for (size_t i = 0; i < count; ++i)
    {
        ids[i] = 100 + (uint32_t)i;
    }
    const struct game_start_input input = {
        .player_ids = ids,
        .player_count = count,
        .now_ms = 1000,
        .random_seed = 7
    };
    struct game_event_batch events = {0};
    return game_init(game, &input, &events) == GAME_RESULT_OK;
}

static struct game_player *find_role(struct game *game, enum game_role role,
                                     size_t occurrence)
{
    for (size_t i = 0; i < game->player_count; ++i)
    {
        if (game->players[i].role == role && occurrence-- == 0)
        {
            return &game->players[i];
        }
    }
    return NULL;
}

static const struct game_event *find_event(const struct game_event_batch *events,
                                            enum game_event_type type)
{
    for (size_t i = 0; i < events->count; ++i)
    {
        if (events->events[i].type == type)
        {
            return &events->events[i];
        }
    }
    return NULL;
}

static bool test_night_leave_keeps_seer_and_guard_actions(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 7));
    struct game_player *wolf = find_role(&game, GAME_ROLE_WEREWOLF, 0);
    struct game_player *seer = find_role(&game, GAME_ROLE_SEER, 0);
    struct game_player *guard = find_role(&game, GAME_ROLE_GUARD, 0);
    struct game_player *target = find_role(&game, GAME_ROLE_VILLAGER, 0);
    CHECK(wolf && seer && guard && target);

    wolf->night_action_submitted = true;
    wolf->night_target_id = target->id;
    seer->night_action_submitted = true;
    seer->night_target_id = target->id;
    guard->night_action_submitted = true;
    guard->night_target_id = target->id;
    guard->last_guarded_id = seer->id;
    uint64_t deadline = game.deadline_ms;

    CHECK(game_handle_player_left(&game, target->id, 2000, &events) ==
          GAME_RESULT_OK);
    CHECK(!target->connected && !target->alive);
    CHECK(!wolf->night_action_submitted && wolf->night_target_id == 0);
    CHECK(seer->night_action_submitted && seer->night_target_id == target->id);
    CHECK(guard->night_action_submitted && guard->night_target_id == target->id);
    CHECK(guard->last_guarded_id == seer->id);
    CHECK(game.phase == GAME_PHASE_NIGHT && game.deadline_ms == deadline);
    CHECK(events.count == 0);

    const struct game_command action = {
        .type = GAME_COMMAND_NIGHT_ACTION,
        .data.night_action.target_player_id = seer->id
    };
    CHECK(game_handle_command(&game, wolf->id, 3000, &action, &events) ==
          GAME_RESULT_OK);
    CHECK(wolf->night_action_submitted);
    const struct game_command second_action = {
        .type = GAME_COMMAND_NIGHT_ACTION,
        .data.night_action.target_player_id = wolf->id
    };
    CHECK(game_handle_command(&game, seer->id, 3001, &second_action, &events) ==
          GAME_RESULT_UNAUTHORIZED);
    CHECK(game_handle_command(&game, guard->id, 3001, &second_action, &events) ==
          GAME_RESULT_UNAUTHORIZED);
    CHECK(game_handle_timeout(&game, deadline, &events) == GAME_RESULT_OK);
    CHECK(game.phase != GAME_PHASE_NIGHT || game_is_over(&game));
    return true;
}

static bool test_vote_for_leaver_is_discarded_without_revote(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 7));
    game.phase = GAME_PHASE_DAY_VOTE;
    struct game_player *target = find_role(&game, GAME_ROLE_VILLAGER, 0);
    struct game_player *voter = find_role(&game, GAME_ROLE_VILLAGER, 1);
    struct game_player *other = find_role(&game, GAME_ROLE_VILLAGER, 2);
    CHECK(target && voter && other);
    voter->vote_submitted = true;
    voter->vote_target_id = target->id;
    other->vote_submitted = true;
    other->vote_target_id = 0;
    uint64_t deadline = game.deadline_ms;

    CHECK(game_handle_player_left(&game, target->id, 2000, &events) ==
          GAME_RESULT_OK);
    CHECK(voter->vote_submitted && voter->vote_target_id == 0);
    CHECK(other->vote_submitted && other->vote_target_id == 0);
    CHECK(game.phase == GAME_PHASE_DAY_VOTE && game.deadline_ms == deadline);
    CHECK(events.count == 0);

    const struct game_command vote = {
        .type = GAME_COMMAND_DAY_VOTE,
        .data.day_vote.target_player_id = 0
    };
    CHECK(game_handle_command(&game, voter->id, 3000, &vote, &events) ==
          GAME_RESULT_UNAUTHORIZED);
    CHECK(voter->vote_submitted);
    CHECK(game_handle_timeout(&game, deadline, &events) == GAME_RESULT_OK);
    const struct game_event *day = find_event(&events, GAME_EVENT_DAY_RESULT);
    CHECK(day && day->data.day_result.executed_player_id == 0);
    CHECK(game.phase != GAME_PHASE_DAY_VOTE || game_is_over(&game));
    return true;
}

static bool test_night_settles_when_last_actor_leaves(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 5));
    struct game_player *wolf = find_role(&game, GAME_ROLE_WEREWOLF, 0);
    struct game_player *seer = find_role(&game, GAME_ROLE_SEER, 0);
    struct game_player *guard = find_role(&game, GAME_ROLE_GUARD, 0);
    struct game_player *target = find_role(&game, GAME_ROLE_VILLAGER, 0);
    CHECK(wolf && seer && guard && target);
    wolf->night_action_submitted = true;
    wolf->night_target_id = target->id;
    seer->night_action_submitted = true;
    seer->night_target_id = wolf->id;
    uint64_t old_deadline = game.deadline_ms;

    CHECK(game_handle_player_left(&game, guard->id, 2000, &events) ==
          GAME_RESULT_OK);
    CHECK(game.phase == GAME_PHASE_DAY_DISCUSS);
    CHECK(game.deadline_ms == 2000 +
          (uint64_t)GAME_DAY_DISCUSS_DURATION_SEC * 1000);
    CHECK(game.deadline_ms != old_deadline);
    const struct game_event *night = find_event(&events, GAME_EVENT_NIGHT_RESULT);
    const struct game_event *phase = find_event(&events, GAME_EVENT_PHASE_CHANGE);
    CHECK(night && night->data.night_result.killed_player_id == target->id);
    CHECK(phase && phase->data.phase_change.phase == GAME_PHASE_DAY_DISCUSS);
    return true;
}

static bool test_night_settles_with_seer_and_guard_target_gone(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 5));
    struct game_player *wolf = find_role(&game, GAME_ROLE_WEREWOLF, 0);
    struct game_player *seer = find_role(&game, GAME_ROLE_SEER, 0);
    struct game_player *guard = find_role(&game, GAME_ROLE_GUARD, 0);
    struct game_player *leaver = find_role(&game, GAME_ROLE_VILLAGER, 0);
    struct game_player *victim = find_role(&game, GAME_ROLE_VILLAGER, 1);
    CHECK(wolf && seer && guard && leaver && victim);
    wolf->night_action_submitted = true;
    wolf->night_target_id = victim->id;
    seer->night_action_submitted = true;
    seer->night_target_id = leaver->id;
    guard->night_action_submitted = true;
    guard->night_target_id = leaver->id;

    CHECK(game_handle_player_left(&game, leaver->id, 2000, &events) ==
          GAME_RESULT_OK);
    const struct game_event *night = find_event(&events, GAME_EVENT_NIGHT_RESULT);
    CHECK(night && night->data.night_result.killed_player_id == victim->id);
    CHECK(game.phase == GAME_PHASE_DAY_DISCUSS);
    CHECK(!victim->alive);
    CHECK(guard->last_guarded_id == leaver->id);
    return true;
}

static bool test_dead_player_leave_only_disconnects(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 7));
    struct game_player *dead = find_role(&game, GAME_ROLE_VILLAGER, 0);
    struct game_player *seer = find_role(&game, GAME_ROLE_SEER, 0);
    CHECK(dead && seer);
    dead->alive = false;
    seer->night_action_submitted = true;
    seer->night_target_id = dead->id;
    uint64_t deadline = game.deadline_ms;
    CHECK(game_handle_player_left(&game, dead->id, 2000, &events) ==
          GAME_RESULT_OK);
    CHECK(!dead->connected && !dead->alive);
    CHECK(seer->night_action_submitted && seer->night_target_id == dead->id);
    CHECK(game.phase == GAME_PHASE_NIGHT && game.deadline_ms == deadline);
    CHECK(events.count == 0);
    return true;
}

static bool test_leaving_wolf_ends_game(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 5));
    struct game_player *wolf = find_role(&game, GAME_ROLE_WEREWOLF, 0);
    CHECK(wolf != NULL);
    CHECK(game_handle_player_left(&game, wolf->id, 2000, &events) ==
          GAME_RESULT_OK);
    CHECK(game_is_over(&game) && game.winner == GAME_FACTION_VILLAGE);
    CHECK(game_next_deadline_ms(&game) == UINT64_MAX);
    const struct game_event *over = find_event(&events, GAME_EVENT_GAME_OVER);
    CHECK(over && over->data.game_over.winner == GAME_FACTION_VILLAGE);
    CHECK(over->recipient_count == 4);
    for (size_t i = 0; i < over->recipient_count; ++i)
    {
        CHECK(over->recipient_ids[i] != wolf->id);
    }
    return true;
}

static bool test_leaving_villager_can_give_wolves_win(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 5));
    struct game_player *wolf = find_role(&game, GAME_ROLE_WEREWOLF, 0);
    CHECK(wolf != NULL);
    size_t dead_villagers = 0;
    struct game_player *leaver = NULL;
    for (size_t i = 0; i < game.player_count; ++i)
    {
        struct game_player *player = &game.players[i];
        if (player->role == GAME_ROLE_WEREWOLF)
        {
            continue;
        }
        if (dead_villagers < 2)
        {
            player->alive = false;
            ++dead_villagers;
        }
        else if (leaver == NULL)
        {
            leaver = player;
        }
    }
    CHECK(leaver != NULL);
    CHECK(game_handle_player_left(&game, leaver->id, 2000, &events) ==
          GAME_RESULT_OK);
    CHECK(game_is_over(&game) && game.winner == GAME_FACTION_WEREWOLF);
    CHECK(find_event(&events, GAME_EVENT_GAME_OVER) != NULL);
    return true;
}

static bool test_winner_is_evaluated_after_all_departures(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 5));
    struct game_player *wolf = find_role(&game, GAME_ROLE_WEREWOLF, 0);
    struct game_player *villager = find_role(&game, GAME_ROLE_VILLAGER, 0);
    struct game_player *seer = find_role(&game, GAME_ROLE_SEER, 0);
    struct game_player *guard = find_role(&game, GAME_ROLE_GUARD, 0);
    CHECK(wolf && villager && seer && guard);
    seer->alive = false;
    guard->alive = false;

    uint32_t departing[] = {villager->id, wolf->id};
    CHECK(game_handle_players_left(&game, departing, 2, 2000, &events) ==
          GAME_RESULT_OK);
    CHECK(!villager->connected && !wolf->connected);
    CHECK(game_is_over(&game) && game.winner == GAME_FACTION_VILLAGE);
    CHECK(events.count == 1 && events.events[0].type == GAME_EVENT_GAME_OVER);
    const struct game_event *over = &events.events[0];
    CHECK(over->data.game_over.winner == GAME_FACTION_VILLAGE);
    CHECK(over->recipient_count == 3);
    for (size_t i = 0; i < over->recipient_count; ++i)
    {
        CHECK(over->recipient_ids[i] != villager->id &&
              over->recipient_ids[i] != wolf->id);
    }
    return true;
}

static bool test_duplicate_and_unknown_leave(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 7));
    uint32_t id = find_role(&game, GAME_ROLE_VILLAGER, 0)->id;
    CHECK(game_handle_player_left(&game, id, 2000, &events) == GAME_RESULT_OK);
    CHECK(game_handle_player_left(&game, id, 2001, &events) ==
          GAME_RESULT_UNAUTHORIZED);
    CHECK(events.count == 0);
    CHECK(game_handle_player_left(&game, 999, 2001, &events) ==
          GAME_RESULT_UNAUTHORIZED);
    CHECK(events.count == 0);
    return true;
}

int main(void)
{
    if (!test_night_leave_keeps_seer_and_guard_actions() ||
        !test_vote_for_leaver_is_discarded_without_revote() ||
        !test_night_settles_when_last_actor_leaves() ||
        !test_night_settles_with_seer_and_guard_target_gone() ||
        !test_dead_player_leave_only_disconnects() ||
        !test_leaving_wolf_ends_game() ||
        !test_leaving_villager_can_give_wolves_win() ||
        !test_winner_is_evaluated_after_all_departures() ||
        !test_duplicate_and_unknown_leave())
    {
        return 1;
    }
    puts("PASS: game player leave tests");
    return 0;
}
