#include "server/game.h"

#include <stdio.h>
#include <string.h>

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

static bool init_game(struct game *game, size_t count, uint32_t base,
                      uint64_t now, uint64_t seed)
{
    uint32_t ids[PROTOCOL_MAX_PLAYERS];
    for (size_t i = 0; i < count; ++i)
        ids[i] = base + (uint32_t)i;
    const struct game_start_input input = {
        .player_ids = ids, .player_count = count,
        .now_ms = now, .random_seed = seed
    };
    struct game_event_batch events = {0};
    return game_init(game, &input, &events) == GAME_RESULT_OK;
}

static struct game_player *role_player(struct game *game,
                                       enum game_role role, size_t occurrence)
{
    for (size_t i = 0; i < game->player_count; ++i)
        if (game->players[i].role == role && occurrence-- == 0)
            return &game->players[i];
    return NULL;
}

static bool has_recipient(const struct game_event *event, uint32_t id)
{
    for (size_t i = 0; i < event->recipient_count; ++i)
        if (event->recipient_ids[i] == id)
            return true;
    return false;
}

static const struct game_event *event_of(const struct game_event_batch *events,
                                         enum game_event_type type)
{
    for (size_t i = 0; i < events->count; ++i)
        if (events->events[i].type == type)
            return &events->events[i];
    return NULL;
}

static enum game_result chat(struct game *game, uint32_t actor,
                             enum game_chat_scope scope, const char *text,
                             struct game_event_batch *events)
{
    const struct game_command command = {
        .type = GAME_COMMAND_CHAT,
        .data.chat = { .scope = scope, .message = (const uint8_t *)text,
                       .message_length = strlen(text) }
    };
    return game_handle_command(game, actor, 1, &command, events);
}

static enum game_result vote(struct game *game, uint32_t actor,
                             uint32_t target,
                             struct game_event_batch *events)
{
    const struct game_command command = {
        .type = GAME_COMMAND_DAY_VOTE,
        .data.day_vote.target_player_id = target
    };
    return game_handle_command(game, actor, 1, &command, events);
}

static void set_phase(struct game *game, enum game_phase phase)
{
    game->phase = phase;
    game->phase_started_ms = 100;
    uint64_t duration = phase == GAME_PHASE_DAY_DISCUSS
        ? GAME_DAY_DISCUSS_DURATION_SEC : GAME_DAY_VOTE_DURATION_SEC;
    game->deadline_ms = 100 + duration * UINT64_C(1000);
}

static bool test_day_and_wolf_chat_rules(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 7, 100, 0, 11));
    struct game_player *wolf = role_player(&game, GAME_ROLE_WEREWOLF, 0);
    struct game_player *dead_wolf = role_player(&game, GAME_ROLE_WEREWOLF, 1);
    struct game_player *villager = role_player(&game, GAME_ROLE_VILLAGER, 0);
    CHECK(wolf && dead_wolf && villager);

    set_phase(&game, GAME_PHASE_DAY_DISCUSS);
    dead_wolf->alive = false;
    CHECK(chat(&game, villager->id, GAME_CHAT_VILLAGE, "Xin chao", &events) == GAME_RESULT_OK);
    const struct game_event *message = event_of(&events, GAME_EVENT_CHAT);
    CHECK(message && message->recipient_count == game.player_count);
    CHECK(message->data.chat.scope == GAME_CHAT_VILLAGE);
    CHECK(has_recipient(message, villager->id));
    CHECK(has_recipient(message, dead_wolf->id));
    events.count = 0;
    CHECK(chat(&game, wolf->id, GAME_CHAT_WEREWOLF, "ban dem", &events) == GAME_RESULT_WRONG_PHASE);
    CHECK(events.count == 0);

    set_phase(&game, GAME_PHASE_NIGHT);
    dead_wolf->alive = false;
    CHECK(chat(&game, wolf->id, GAME_CHAT_WEREWOLF, "chi soi song", &events) == GAME_RESULT_OK);
    message = event_of(&events, GAME_EVENT_CHAT);
    CHECK(message && message->recipient_count == 1);
    CHECK(has_recipient(message, wolf->id));
    CHECK(!has_recipient(message, dead_wolf->id));
    CHECK(!has_recipient(message, villager->id));
    events.count = 0;
    CHECK(chat(&game, villager->id, GAME_CHAT_WEREWOLF, "khong phai soi", &events) == GAME_RESULT_UNAUTHORIZED);
    CHECK(chat(&game, villager->id, GAME_CHAT_VILLAGE, "sai pha", &events) == GAME_RESULT_WRONG_PHASE);
    CHECK(events.count == 0);
    CHECK(chat(&game, dead_wolf->id, GAME_CHAT_WEREWOLF, "da chet", &events) == GAME_RESULT_UNAUTHORIZED);
    return true;
}

static bool test_vote_validation_and_winner(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 5, 200, 0, 22));
    struct game_player *wolf = role_player(&game, GAME_ROLE_WEREWOLF, 0);
    CHECK(wolf != NULL);
    set_phase(&game, GAME_PHASE_DAY_VOTE);
    CHECK(vote(&game, wolf->id, wolf->id, &events) == GAME_RESULT_INVALID_TARGET);
    CHECK(!wolf->vote_submitted);

    struct game_player *voters[PROTOCOL_MAX_PLAYERS];
    size_t count = 0;
    for (size_t i = 0; i < game.player_count; ++i)
        if (game.players[i].id != wolf->id)
            voters[count++] = &game.players[i];
    for (size_t i = 0; i < count; ++i)
        CHECK(vote(&game, voters[i]->id, wolf->id, &events) == GAME_RESULT_OK);
    CHECK(vote(&game, wolf->id, voters[0]->id, &events) == GAME_RESULT_OK);
    CHECK(game.phase == GAME_PHASE_DAY_VOTE && events.count == 0);
    CHECK(game_handle_timeout(&game, game.deadline_ms - 1, &events) == GAME_RESULT_OK);
    CHECK(game.phase == GAME_PHASE_DAY_VOTE && events.count == 0);
    CHECK(game_handle_timeout(&game, game.deadline_ms, &events) == GAME_RESULT_OK);
    CHECK(game_is_over(&game));
    CHECK(game.winner == GAME_FACTION_VILLAGE);
    CHECK(!wolf->alive);
    CHECK(events.count == 3);
    CHECK(events.events[0].type == GAME_EVENT_DAY_RESULT);
    CHECK(events.events[1].type == GAME_EVENT_ROLE_REVEAL);
    CHECK(events.events[1].recipient_count == 1);
    CHECK(events.events[1].recipient_ids[0] == wolf->id);
    CHECK(events.events[2].type == GAME_EVENT_GAME_OVER);
    CHECK(event_of(&events, GAME_EVENT_DAY_RESULT)->data.day_result.executed_player_id == wolf->id);
    CHECK(event_of(&events, GAME_EVENT_GAME_OVER)->data.game_over.winner == GAME_FACTION_VILLAGE);
    return true;
}

static bool test_repeat_vote_dead_voter_and_tie_white(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 7, 300, 0, 33));
    set_phase(&game, GAME_PHASE_DAY_VOTE);
    struct game_player *voter = &game.players[0];
    struct game_player *target_a = &game.players[1];
    struct game_player *target_b = &game.players[2];
    CHECK(vote(&game, voter->id, target_a->id, &events) == GAME_RESULT_OK);
    events.count = 0;
    CHECK(vote(&game, voter->id, target_b->id, &events) == GAME_RESULT_UNAUTHORIZED);
    CHECK(voter->vote_target_id == target_a->id);
    CHECK(events.count == 0);
    struct game_player *dead = &game.players[3];
    dead->alive = false;
    CHECK(vote(&game, dead->id, 0, &events) == GAME_RESULT_UNAUTHORIZED);

    /* Complete ballots with a tie between two living targets. */
    bool target_a_voted = true, target_b_voted = false;
    for (size_t i = 0; i < game.player_count; ++i)
    {
        struct game_player *p = &game.players[i];
        if (!p->alive || p->vote_submitted) continue;
        uint32_t choice = 0;
        if (p->id != target_a->id && !target_a_voted) {
            choice = target_a->id; target_a_voted = true;
        } else if (p->id != target_b->id && !target_b_voted) {
            choice = target_b->id; target_b_voted = true;
        }
        CHECK(vote(&game, p->id, choice, &events) == GAME_RESULT_OK);
    }
    CHECK(game_handle_timeout(&game, game.deadline_ms, &events) == GAME_RESULT_OK);
    const struct game_event *result = event_of(&events, GAME_EVENT_DAY_RESULT);
    CHECK(result && result->data.day_result.executed_player_id == 0);
    CHECK(game.phase == GAME_PHASE_NIGHT);
    CHECK(target_a->alive && target_b->alive);

    struct game white = {0};
    CHECK(init_game(&white, 5, 400, 0, 44));
    set_phase(&white, GAME_PHASE_DAY_VOTE);
    memset(&events, 0, sizeof events);
    for (size_t i = 0; i < white.player_count; ++i)
        CHECK(vote(&white, white.players[i].id, 0, &events) == GAME_RESULT_OK);
    CHECK(game_handle_timeout(&white, white.deadline_ms, &events) == GAME_RESULT_OK);
    result = event_of(&events, GAME_EVENT_DAY_RESULT);
    CHECK(result && result->data.day_result.executed_player_id == 0);
    CHECK(white.phase == GAME_PHASE_NIGHT);
    return true;
}

static bool test_timeout_closes_voting_and_discussion(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 5, 500, 0, 55));
    set_phase(&game, GAME_PHASE_DAY_DISCUSS);
    CHECK(game_handle_timeout(&game, game.deadline_ms, &events) == GAME_RESULT_OK);
    CHECK(game.phase == GAME_PHASE_DAY_VOTE);
    CHECK(game.deadline_ms == UINT64_C(120100));
    events.count = 0;
    CHECK(game_handle_timeout(&game, game.deadline_ms, &events) == GAME_RESULT_OK);
    const struct game_event *result = event_of(&events, GAME_EVENT_DAY_RESULT);
    CHECK(result && result->data.day_result.executed_player_id == 0);
    CHECK(game.phase == GAME_PHASE_NIGHT);
    CHECK(game.round_number == 2);
    return true;
}

static bool test_custom_phase_times(void)
{
    const uint32_t ids[] = {1, 2, 3, 4, 5, 6, 7};
    const struct game_start_input input = {
        .player_ids = ids, .player_count = 7,
        .now_ms = 100, .random_seed = 12, .times = {6, 25, 9}
    };
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(game_init(&game, &input, &events) == GAME_RESULT_OK);
    CHECK(events.events[events.count - 1].data.phase_change.duration_sec == 6);
    CHECK(game.deadline_ms == 6100);

    CHECK(game_handle_timeout(&game, 6100, &events) == GAME_RESULT_OK);
    CHECK(game.phase == GAME_PHASE_DAY_DISCUSS && game.deadline_ms == 31100);
    CHECK(events.events[events.count - 1].data.phase_change.duration_sec == 25);
    CHECK(game_handle_timeout(&game, 31100, &events) == GAME_RESULT_OK);
    CHECK(game.phase == GAME_PHASE_DAY_VOTE && game.deadline_ms == 40100);
    CHECK(events.events[events.count - 1].data.phase_change.duration_sec == 9);
    CHECK(game_handle_timeout(&game, 40100, &events) == GAME_RESULT_OK);
    CHECK(game.phase == GAME_PHASE_NIGHT && game.deadline_ms == 46100);
    CHECK(events.events[events.count - 1].data.phase_change.duration_sec == 6);
    return true;
}

static bool check_reveal(const struct game *game,
                         const struct game_event_batch *events, uint32_t victim)
{
    CHECK(events->count == 3);
    CHECK(events->events[0].type == GAME_EVENT_NIGHT_RESULT ||
          events->events[0].type == GAME_EVENT_DAY_RESULT);
    const struct game_event *reveal = &events->events[1];
    CHECK(reveal->type == GAME_EVENT_ROLE_REVEAL);
    CHECK(reveal->recipient_count == 1 && reveal->recipient_ids[0] == victim);
    CHECK(!game_find_player(game, victim)->alive);
    CHECK(events->events[2].type == GAME_EVENT_PHASE_CHANGE ||
          events->events[2].type == GAME_EVENT_GAME_OVER);
    size_t count = 0;
    for (size_t i = 0; i < game->player_count; ++i) {
        if (!game->players[i].connected) continue;
        CHECK(reveal->data.role_reveal.player_ids[count] == game->players[i].id);
        CHECK(reveal->data.role_reveal.roles[count] == game->players[i].role);
        ++count;
    }
    CHECK(reveal->data.role_reveal.count == count);
    return true;
}

static bool test_dead_chat_and_reveal(void)
{
    struct game game = {0};
    struct game_event_batch events = {0};
    CHECK(init_game(&game, 7, 600, 0, 66));
    struct game_player *wolf = role_player(&game, GAME_ROLE_WEREWOLF, 0);
    struct game_player *victim = role_player(&game, GAME_ROLE_VILLAGER, 0);
    struct game_player *leaver = role_player(&game, GAME_ROLE_VILLAGER, 1);
    CHECK(wolf && victim && leaver);
    CHECK(game_handle_player_left(&game, leaver->id, 1, &events) == GAME_RESULT_OK);
    CHECK(event_of(&events, GAME_EVENT_ROLE_REVEAL) == NULL);
    wolf->night_action_submitted = true;
    wolf->night_target_id = victim->id;
    CHECK(game_handle_timeout(&game, game.deadline_ms, &events) == GAME_RESULT_OK);
    CHECK(check_reveal(&game, &events, victim->id));
    CHECK(game_handle_timeout(&game, game.deadline_ms - 1, &events) == GAME_RESULT_OK);
    CHECK(events.count == 0);

    /* A second death includes the old dead member, but only reveals to the new one. */
    set_phase(&game, GAME_PHASE_DAY_VOTE);
    for (size_t i = 0; i < game.player_count; ++i) {
        struct game_player *p = &game.players[i];
        if (p->alive && p->id != wolf->id) {
            p->vote_submitted = true;
            p->vote_target_id = wolf->id;
        }
    }
    CHECK(game_handle_timeout(&game, game.deadline_ms, &events) == GAME_RESULT_OK);
    CHECK(check_reveal(&game, &events, wolf->id));
    CHECK(!game_is_over(&game));
    const enum game_phase phases[] = {GAME_PHASE_NIGHT, GAME_PHASE_DAY_DISCUSS,
                                      GAME_PHASE_DAY_VOTE};
    uint32_t living = role_player(&game, GAME_ROLE_WEREWOLF, 1)->id;
    for (size_t i = 0; i < 3; ++i) {
        set_phase(&game, phases[i]);
        CHECK(chat(&game, victim->id, GAME_CHAT_DEAD, "ghost", &events) == GAME_RESULT_OK);
        CHECK(events.count == 1 && events.events[0].recipient_count == 2);
        CHECK(has_recipient(&events.events[0], victim->id));
        CHECK(has_recipient(&events.events[0], wolf->id));
        CHECK(!has_recipient(&events.events[0], living));
        CHECK(!has_recipient(&events.events[0], leaver->id));
        CHECK(chat(&game, living, GAME_CHAT_DEAD, "no", &events) == GAME_RESULT_UNAUTHORIZED);
        CHECK(chat(&game, victim->id, GAME_CHAT_VILLAGE, "no", &events) == GAME_RESULT_UNAUTHORIZED);
        CHECK(chat(&game, victim->id, GAME_CHAT_WEREWOLF, "no", &events) == GAME_RESULT_UNAUTHORIZED);
        CHECK(chat(&game, leaver->id, GAME_CHAT_DEAD, "no", &events) == GAME_RESULT_UNAUTHORIZED);
    }
    set_phase(&game, GAME_PHASE_DAY_DISCUSS);
    CHECK(chat(&game, living, GAME_CHAT_VILLAGE, "hello", &events) == GAME_RESULT_OK);
    CHECK(has_recipient(&events.events[0], victim->id));
    CHECK(game_handle_player_left(&game, wolf->id, 2, &events) == GAME_RESULT_OK);
    CHECK(events.count == 0);
    CHECK(chat(&game, victim->id, GAME_CHAT_DEAD, "alone", &events) == GAME_RESULT_OK);
    CHECK(events.events[0].recipient_count == 1);
    /* A failure after appending result/reveal must roll back the death and batch. */
    for (size_t phase_index = 0; phase_index < 2; ++phase_index) {
        struct game failing = game;
        failing.phase = phase_index == 0 ? GAME_PHASE_NIGHT : GAME_PHASE_DAY_VOTE;
        uint32_t target = role_player(&failing, GAME_ROLE_GUARD, 0)->id;
        for (size_t i = 0; i < failing.player_count; ++i) {
            struct game_player *p = &failing.players[i];
            p->night_action_submitted = p->alive && p->role == GAME_ROLE_WEREWOLF;
            p->night_target_id = target;
            p->vote_submitted = p->alive && p->id != target;
            p->vote_target_id = target;
        }
        struct game saved = failing;
        CHECK(game_handle_timeout(&failing, UINT64_MAX - 1, &events) == GAME_RESULT_INTERNAL);
        CHECK(events.count == 0);
        CHECK(memcmp(&failing, &saved, sizeof saved) == 0);
    }
    game.phase = GAME_PHASE_OVER;
    CHECK(chat(&game, victim->id, GAME_CHAT_DEAD, "over", &events) == GAME_RESULT_WRONG_PHASE);
    CHECK(events.count == 0);
    return true;
}

int main(void)
{
    if (!test_dead_chat_and_reveal() ||
        !test_day_and_wolf_chat_rules() || !test_vote_validation_and_winner() ||
        !test_repeat_vote_dead_voter_and_tie_white() ||
        !test_timeout_closes_voting_and_discussion() ||
        !test_custom_phase_times()) return 1;
    puts("PASS: game day chat and voting tests");
    return 0;
}
