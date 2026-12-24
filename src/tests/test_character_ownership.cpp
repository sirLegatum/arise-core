// A player sees and touches only their own characters (docs/accounts.md "Characters"; docs/account-identity.md; plan section 5).
//
//  (a) migration 74: the rows written after 73 are backfilled with the development account, the owner column is NOT NULL and the old
//      text column and its index are gone, a name is unique per world ignoring case, and the development account's rows are exempt.
//  (b) CharacterStore: list_for / count_for / owned / remove_owned name their account; add_within holds the cap of 8 even when two
//      streams of one account race for the last place.
//  (c) the lobby, over real gRPC streams of two accounts: each sees, selects, can-deletes, deletes and plays only its own character;
//      a character of somebody else answers exactly like a missing one (239) and changes no row and fires no hook; the 9th character
//      is 228; a name clash (any case, same world) is 227, another world is fine, two accounts racing for one name give one winner;
//      CheckCharacterName looks the name up; the development account (AOC_AUTH=allow) is exempt from the clash and sees only its own.
//  (d) the profile a connection gets (name, class, customization) comes from ITS character id: two connections entering at the same
//      time never mix their names, and a profile is read once.
//
// Needs the operator's database: set AOC_DATABASE_URL to run it. It works in a database of its own (aoc::test::OwnDatabase). Every check
// throws rather than assert()s, so a failed one still leaves through OwnDatabase's destructor, which drops the database.
#include "features/accounts/data/session_token.h"
#include "features/accounts/net/game_token_resolver.h"
#include "features/accounts/storage/account_store.h"
#include "features/players/net/character_profile.h"
#include "services/xclient/xclient_service.h"
#include "storage/postgres/schema.h"
#include "tests/pg_test_schema.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using aoc::accounts::GameTokenResolver;
using aoc::net::EntryTickets;
using aoc::storage::pg::CharacterRecord;
using aoc::storage::pg::CharacterStore;
using aoc::storage::pg::Database;
using Wrapper = ics_common::MessageWrapper;

namespace {

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

// The development world of the lobby (make_default_worlds): its GetWorlds count is what the lobby reports per account.
constexpr const char* kWorld = "aoc-dev-minikube-minikube";
constexpr const char* kOtherWorld = "na-east-live-01";
const std::string kDev(aoc::accounts::kDevAccountId);

int64_t count(Database& database, const std::string& sql, const aoc::storage::pg::Parameters& parameters = {}) {
    return database.session().exec(sql, parameters).integer(0, 0);
}

std::string sqlstate_of(const std::function<void()>& action) {
    try {
        action();
    } catch (const aoc::storage::pg::DatabaseError& error) {
        return error.sqlstate();
    }
    return "";
}

// Every row of the table in one text: what "no row changed" compares.
std::string rows_of(Database& database) {
    const auto rows = database.session().exec(
        "select id || '|' || name || '|' || world_id || '|' || account_id::text || '|' || level::text from player.characters order by id");
    std::string all;
    for (int row = 0; row < rows.rows(); ++row) all += rows.text(row, 0) + "\n";
    return all;
}

// ---- the lobby behind a real gRPC server, one stream per player ----

struct Rig {
    XClientServiceImpl service;
    std::unique_ptr<grpc::Server> server;
    std::unique_ptr<ics_xclient::XClientService::Stub> stub;
    std::atomic<int> hook_calls{0};
    // Two advertised worlds: the default one and kOtherWorld (a create names a world the lobby must know).
    Rig(Database& database, const GameTokenResolver* resolver, bool require)
        : service({{kWorld, "[EMU] Local Server", true, 0, 0, 0}, {kOtherWorld, "[EMU] Other", true, 0, 0, 0}}, database) {
        service.set_account_binding(resolver, require);
        service.set_character_deleting_hook([this](const std::string&) {
            ++hook_calls;
            return std::function<void()>();
        });
        grpc::ServerBuilder builder;
        int port = 0;
        builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
        builder.RegisterService(&service);
        server = builder.BuildAndStart();
        check(server && port, "the lobby server did not start");
        stub = ics_xclient::XClientService::NewStub(
            grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
    }
    ~Rig() {
        server->Shutdown();
        server->Wait();
    }
};

struct Conv {
    grpc::ClientContext context;
    std::unique_ptr<grpc::ClientReaderWriter<Wrapper, Wrapper>> stream;
    bool finished = false;
    explicit Conv(Rig& rig) {
        context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
        stream = rig.stub->ProcessXClientMessage(&context);
    }
    ~Conv() {
        if (!finished) context.TryCancel();
    }
    // Opens the stream with `token` (empty: the development account under allow) and returns the SessionReply.
    Wrapper open(const std::string& token) {
        ics_common::SessionRequest request;
        request.set_request_type(ics_common::SESSION_REQUEST_TYPE_OPEN);
        send("ics_common.SessionRequest", request, token);
        auto reply = read();
        check(reply.status_code() == ics_common::ICS_STATUS_CODE_SUCCESS, "the stream binds");
        return reply;
    }
    void send(const std::string& type, const google::protobuf::Message& message, const std::string& token = "") {
        Wrapper w;
        w.set_message_type_name(type);
        w.set_message_data(message.SerializeAsString());
        auto* tags = w.mutable_system_data()->mutable_tags();
        (*tags)["client_id"] = "test-client";
        if (!token.empty()) (*tags)["auth_token"] = token;
        check(stream->Write(w), "write to the lobby stream failed");
    }
    Wrapper read() {
        Wrapper reply;
        check(stream->Read(&reply), "the lobby stream ended where a reply was expected");
        return reply;
    }
    Wrapper call(const std::string& type, const google::protobuf::Message& message) {
        send(type, message);
        return read();
    }
    void finish() {
        stream->WritesDone();
        Wrapper rest;
        while (stream->Read(&rest)) {
        }
        finished = true;
        check(stream->Finish().ok(), "the stream ends cleanly");
    }
};

// The customization JSON the client embeds in its CreateCharacterInfo (the extractor looks for the object, whatever surrounds it).
std::string customization_of(const std::string& name, const std::string& cls) {
    return "{\"presetGuid\":\"preset-" + name + "\",\"class\":\"" + cls + "\",\"race\":\"Kaelar\",\"gender\":\"Male\",\"skinColorHue\":0.25}";
}

struct Made {
    ics_common::IcsStatusCode status;
    std::string id;
};

Made create(Conv& conv, const std::string& name, const std::string& world = kWorld, const std::string& cls = "Fighter") {
    ics_xclient::CreateCharacterRequest request;
    request.set_character_name(name);
    request.set_world_id(world);
    request.set_create_character_info_raw("\x0a\x02xx" + customization_of(name, cls));
    const auto reply = conv.call("ics_xclient.CreateCharacterRequest", request);
    ics_xclient::CreateCharacterReply created;
    check(created.ParseFromString(reply.message_data()), "a CreateCharacterReply");
    return {reply.status_code(), created.character_id()};
}

// A create whose request is built by hand: the name, the world and a blob of `blob_bytes` filler bytes.
ics_common::IcsStatusCode create_raw(Conv& conv, const std::string& name, const std::string& world, size_t blob_bytes) {
    ics_xclient::CreateCharacterRequest request;
    request.set_character_name(name);
    request.set_world_id(world);
    request.set_create_character_info_raw(std::string(blob_bytes, 'x'));
    return conv.call("ics_xclient.CreateCharacterRequest", request).status_code();
}

std::vector<std::string> mini_records(const Wrapper& session_reply) {
    ics_common::SessionReply reply;
    check(reply.ParseFromString(session_reply.message_data()), "a SessionReply");
    ics_xclient::PlayerSessionState state;
    check(state.ParseFromString(reply.data_map().at("player_session_state")), "the player_session_state");
    std::vector<std::string> names;
    for (const auto& record : state.character_mini_records()) names.push_back(record.character_name());
    return names;
}

std::vector<std::string> listed_names(Conv& conv, const std::string& world = kWorld) {
    ics_xclient::GetCharactersRequest request;
    request.set_world_id(world);
    const auto reply = conv.call("ics_xclient.GetCharactersRequest", request);
    ics_xclient::GetCharactersReply characters;
    check(reply.status_code() == ics_common::ICS_STATUS_CODE_SUCCESS && characters.ParseFromString(reply.message_data()), "GetCharacters");
    std::vector<std::string> names;
    for (const auto& raw : characters.characters_raw())
        for (const auto& field : decode_raw_proto(raw))
            if (field.field_num == 6 && field.wire_type == 2) names.push_back(field.bytes_val);   // character_name
    return names;
}

int32_t world_count(Conv& conv) {
    const auto reply = conv.call("ics_xclient.GetWorldsRequest", ics_xclient::GetWorldsRequest());
    ics_xclient::GetWorldsReply worlds;
    check(worlds.ParseFromString(reply.message_data()), "GetWorlds");
    for (const auto& world : worlds.worlds())
        if (world.world_id() == kWorld) return world.character_count();
    throw std::runtime_error("the development world is not listed");
}

bool name_available(Conv& conv, const std::string& name, const std::string& world = kWorld) {
    ics_xclient::CheckCharacterNameRequest request;
    request.set_character_name(name);
    request.set_world_id(world);
    const auto reply = conv.call("ics_xclient.CheckCharacterNameRequest", request);
    ics_xclient::CheckCharacterNameReply answer;
    check(reply.status_code() == ics_common::ICS_STATUS_CODE_SUCCESS && answer.ParseFromString(reply.message_data()), "CheckCharacterName");
    return answer.available();
}

// The four requests that name an existing character. Each returns the wrapper; Play's refusal is a single reply.
Wrapper select_character(Conv& conv, const std::string& id) {
    ics_xclient::SelectCharacterRequest request;
    request.set_character_id(id);
    return conv.call("ics_xclient.SelectCharacterRequest", request);
}
Wrapper can_delete(Conv& conv, const std::string& id) {
    ics_xclient::CanDeleteCharacterRequest request;
    request.set_character_id(id);
    return conv.call("ics_xclient.CanDeleteCharacterRequest", request);
}
Wrapper delete_character(Conv& conv, const std::string& id) {
    ics_xclient::DeleteCharacterRequest request;
    request.set_character_id(id);
    return conv.call("ics_xclient.DeleteCharacterRequest", request);
}
Wrapper play_character(Conv& conv, const std::string& id) {
    ics_xclient::PlayRequest request;
    request.set_character_id(id);
    request.set_world_id(kWorld);
    return conv.call("ics_xclient.PlayRequest", request);   // the first reply: 239 for a refusal, ACKNOWLEDGED for a grant
}
aoc::net::EntryTickets::Token play_token(Conv& conv) {
    conv.read();  // PlayRequestStatusReport
    const auto last = conv.read();
    ics_xclient::PlayReply granted;
    check(last.status_code() == ics_common::ICS_STATUS_CODE_SUCCESS && granted.ParseFromString(last.message_data()), "PlayReply");
    const auto token = aoc::net::parse_token(granted.game_connection_token());
    check(token.has_value(), "PlayReply carries a ticket token");
    return *token;
}

// "Somebody else's" and "missing" must be one answer: same status, same reply type, same (empty) body.
bool same_answer(const Wrapper& a, const Wrapper& b) {
    return a.status_code() == b.status_code() && a.message_type_name() == b.message_type_name() && a.message_data() == b.message_data();
}

// ---- accounts and game tokens, through the same AccountStore the resolver uses (as test_xclient_auth does) ----

struct Launch {
    std::string account;  // uuid text
    std::string username;
    aoc::accounts::SessionToken session, access;
    std::string hex() const { return aoc::accounts::canonical_account_id(account); }
};

Launch open_launch(Database& database, aoc::accounts::AccountStore& store, const std::string& username) {
    Launch l;
    l.username = username;
    l.account = database.session().exec("select account.register($1, 'pwhash-marker', null, '203.0.113.7'::inet, 'open')", {username}).text(0, 0);
    l.session = aoc::accounts::mint_token();
    l.access = aoc::accounts::with_new_secret(l.session);
    check(store.open_session(l.account, "launcher", aoc::accounts::session_uuid(l.session),
                             aoc::accounts::secret_hash_bytea(l.session), aoc::accounts::secret_hash_bytea(l.access),
                             "203.0.113.7", "pwhash-marker") == aoc::accounts::OpenResult::Ok,
          "a launcher session opens");
    return l;
}

std::string issue_game_token(aoc::accounts::AccountStore& store, const Launch& l, int ttl_seconds = 3600) {
    const auto game = aoc::accounts::with_new_secret(l.session);
    const auto who = store.issue_game_token(aoc::accounts::session_uuid(l.session), aoc::accounts::secret_hash_bytea(l.access),
                                            aoc::accounts::secret_hash_bytea(game), ttl_seconds);
    check(who.has_value(), "a game token is issued");
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return aoc::accounts::make_game_token(game, l.username, l.hex(), now, now + ttl_seconds);
}

CharacterRecord record_of(const std::string& id, const std::string& name, const std::string& account, uint32_t level = 1,
                          const std::string& world = kWorld) {
    CharacterRecord record;
    record.id = id;
    record.name = name;
    record.world_id = world;
    record.level = level;
    record.account = account;
    return record;
}

// ---- (a) migration 74 ----

void migration_74(Database& database) {
    std::vector<aoc::storage::pg::Migration> through_73;
    for (const auto& migration : aoc::storage::pg::migrations())
        if (aoc::storage::pg::migration_module_of(migration) == "core" && migration.version <= 73) through_73.push_back(migration);
    check(aoc::storage::pg::apply_schema(database, through_73) == 73, "(a) the database stands at 73");
    // Rows as the server of 73 wrote them: the old text column, account_id still NULL (73 set it only for rows that existed then).
    // Two of them share a name: a dev database with duplicate names must still migrate.
    for (const auto& [id, owner] : {std::pair<const char*, const char*>{"m74_dev", "emu_player"}, {"m74_empty", ""}, {"m74_other", "somebody-else"}})
        database.session().exec("insert into player.characters (id, name, world_id, account) values ($1, 'Twin', 'w', $2)", {id, owner});
    check(count(database, "select count(*) from player.characters where account_id is null") == 3, "(a) 73 leaves later rows without an owner");

    check(aoc::storage::pg::apply_schema(database) == 233, "(a) the full list takes the database to 233");
    check(count(database, "select count(*) from player.characters where id like 'm74_%' and account_id = '00000000-0000-0000-0000-000000000001'") == 3,
          "(a) every row without an owner becomes the development account's, whatever its old text said");
    check(count(database, "select count(*) from information_schema.columns where table_schema = 'player' and table_name = 'characters'"
                          " and column_name = 'account'") == 0, "(a) the old text column is gone");
    check(count(database, "select count(*) from pg_indexes where schemaname = 'player' and indexname = 'characters_account'") == 0,
          "(a) and its index");
    check(count(database, "select count(*) from information_schema.columns where table_schema = 'player' and table_name = 'characters'"
                          " and column_name = 'account_id' and is_nullable = 'NO'") == 1, "(a) account_id is NOT NULL");
    // A row written without an owner is the development account's (the column's default), never NULL and never a refusal.
    database.session().exec("insert into player.characters (id, name, world_id) values ('m74_default', 'Twin', 'w')");
    check(count(database, "select count(*) from player.characters where id = 'm74_default' and account_id = '00000000-0000-0000-0000-000000000001'") == 1,
          "(a) an insert without an owner is the development account's");
    // The development account's rows are outside the unique index: four 'Twin's in one world already stand.
    check(count(database, "select count(*) from player.characters where lower(name) = 'twin' and world_id = 'w'") == 4, "(a) duplicate dev names coexist");

    database.session().exec("insert into account.accounts (id, username, password_hash) values ('00000000-0000-0000-0000-0000000000c1', 'Mig_One', '!'),"
                            " ('00000000-0000-0000-0000-0000000000c2', 'Mig_Two', '!')");
    database.session().exec("insert into player.characters (id, name, world_id, account_id) values ('m74_a', 'Zed', 'w', '00000000-0000-0000-0000-0000000000c1')");
    check(sqlstate_of([&] {
              database.session().exec("insert into player.characters (id, name, world_id, account_id) values ('m74_b', 'zED', 'w', '00000000-0000-0000-0000-0000000000c2')");
          }) == "23505", "(a) a name is unique per world ignoring case: 23505");
    database.session().exec("insert into player.characters (id, name, world_id, account_id) values ('m74_c', 'zED', 'other', '00000000-0000-0000-0000-0000000000c2')");
    database.session().exec("insert into player.characters (id, name, world_id) values ('m74_d', 'Zed', 'w')");   // the development account: exempt
    check(count(database, "select count(*) from player.characters where lower(name) = 'zed'") == 3, "(a) another world and the development account may repeat it");
    check(aoc::storage::pg::apply_schema(database) == 233, "(a) applying again changes nothing");
    database.session().exec("delete from player.characters");
    database.session().exec("delete from account.accounts where username in ('Mig_One', 'Mig_Two')");
    std::cout << "  [ok] (a) migration 74: backfill, NOT NULL, old column gone, name unique per world, dev rows exempt\n";
}

// ---- (b) the store ----

void store_rules(Database& database, const Launch& alice, const Launch& bob) {
    CharacterStore store(database);
    const std::string a = alice.hex(), b = bob.hex();
    store.save(record_of("s_a1", "StoreA1", a, 5));
    store.save(record_of("s_a2", "StoreA2", a, 12, kOtherWorld));
    store.save(record_of("s_b1", "StoreB1", b, 30));
    check(store.list_for(a).size() == 2 && store.list_for(b).size() == 1, "(b) list_for: each account sees its own");
    check(store.list_for(a)[0].account == a && store.list_for(a)[0].id == "s_a1", "(b) the owner reads back as 32 hex digits, oldest first");
    check(store.count_for(a, kWorld) == 1 && store.count_for(a, kOtherWorld) == 1 && store.count_for(b, kOtherWorld) == 0,
          "(b) count_for: per account and world");
    check(store.owned("s_a1", a) && !store.owned("s_a1", b) && !store.owned("nope", a), "(b) owned: only for the owner; a missing id is the same nothing");
    check(store.highest_account_level("s_a1") == 12 && store.highest_account_level("s_b1") == 30 && store.highest_account_level("nope") == 0,
          "(b) highest_account_level follows account_id");
    const auto before = rows_of(database);
    check(!store.remove_owned("s_a1", b) && !store.remove_owned("nope", a) && rows_of(database) == before,
          "(b) remove_owned by another account or of a missing id deletes nothing");
    check(store.remove_owned("s_a1", a) && !store.owned("s_a1", a), "(b) the owner deletes in one statement");
    check(store.name_taken("storeB1", kWorld) && !store.name_taken("StoreB1", kOtherWorld) && !store.name_taken("Unused", kWorld),
          "(b) name_taken: case-insensitive, per world");
    for (const auto& id : {"s_a2", "s_b1"}) store.remove(id);

    // The cap: 7 places filled, two streams race for the 8th. Exactly one wins, the other sees Full.
    for (int i = 0; i < 7; ++i) store.save(record_of("cap_" + std::to_string(i), "Cap" + std::to_string(i), a));
    std::atomic<int> created{0}, full{0}, failed{0};
    std::vector<std::thread> racers;
    for (int i = 0; i < 2; ++i)
        racers.emplace_back([&, i] {
            try {
                CharacterStore racer(database);
                (racer.add_within(record_of("race_" + std::to_string(i), "Race" + std::to_string(i), a), 8) == CharacterStore::Added::Created ? created : full)++;
            } catch (const std::exception&) {
                ++failed;
            }
        });
    for (auto& racer : racers) racer.join();
    check(created == 1 && full == 1 && failed == 0 && store.list_for(a).size() == 8, "(b) two creates racing for the last place: one wins, one is Full");
    check(store.add_within(record_of("race_x", "RaceX", a), 8) == CharacterStore::Added::Full && !store.owned("race_x", a), "(b) at the cap nothing is written");
    check(sqlstate_of([&] { store.add_within(record_of("dup_name", "CAP0", b), 8); }) == "23505" && !store.owned("dup_name", b),
          "(b) a name clash is 23505 and writes nothing");
    check(sqlstate_of([&] { store.add_within(record_of("cap_0", "Fresh", b), 8); }) != "" && store.owned("cap_0", a),
          "(b) a create never takes over an existing id");
    database.session().exec("delete from player.characters");
    std::cout << "  [ok] (b) the store: list_for, count_for, owned, remove_owned, name_taken, and the cap held under a race\n";
}

// A committed lobby delete releases the name immediately, not just the character slot.
// Exercise normal authenticated accounts (the development account bypasses the unique index).
void name_reuse_rules(Database& database, const GameTokenResolver& resolver,
                      const std::string& alice_token, const std::string& bob_token,
                      const std::string& alice_hex, const std::string& bob_hex) {
    CharacterStore characters(database);
    Rig rig(database, &resolver, true);
    Conv a(rig), b(rig);
    a.open(alice_token);
    b.open(bob_token);
    for (const auto& [other_account, other_case] :
         {std::pair{false, false}, std::pair{false, true}, std::pair{true, false}, std::pair{true, true}}) {
        const std::string name = "ReuseName", reclaimed = other_case ? "rEUSEnAME" : name;
        const auto original = create(a, name);
        check(original.status == ics_common::ICS_STATUS_CODE_SUCCESS && !original.id.empty(), "(reuse) original created");
        const auto elsewhere = create(b, name, kOtherWorld);
        check(elsewhere.status == ics_common::ICS_STATUS_CODE_SUCCESS, "(reuse) another world holds an independent name");
        const auto before = rows_of(database);
        const int hooks = rig.hook_calls.load();
        check(delete_character(b, original.id).status_code() == ics_common::ICS_STATUS_CODE_ERROR_CHARACTER_REC_NOT_FOUND &&
                  rows_of(database) == before && rig.hook_calls == hooks,
              "(reuse) foreign delete cannot release the name or fire the hook");
        check(!name_available(a, name) && !name_available(b, reclaimed) &&
                  create(b, reclaimed).status == ics_common::ICS_STATUS_CODE_ERROR_EXISTING_NAME_FOUND && rows_of(database) == before,
              "(reuse) a live name blocks either account in either case");

        check(delete_character(a, original.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS &&
                  !characters.find(original.id) && rig.hook_calls == hooks + 1,
              "(reuse) acknowledged owner delete removes the row exactly once");
        check(name_available(a, name) && name_available(b, reclaimed) && !name_available(b, name, kOtherWorld),
              "(reuse) deletion frees the name for both accounts but not the other world's name");
        Conv& claimant = other_account ? b : a;
        const auto replacement = create(claimant, reclaimed);
        check(replacement.status == ics_common::ICS_STATUS_CODE_SUCCESS && !replacement.id.empty() && replacement.id != original.id,
              "(reuse) same/different account and case immediately recreate with a fresh id");
        const auto row = characters.owned(replacement.id, other_account ? bob_hex : alice_hex);
        check(row && row->name == reclaimed && row->level == 1 && row->world_id == kWorld &&
                  count(database, "select count(*) from player.characters where lower(name) = lower($1) and world_id = $2", {name, kWorld}) == 1,
              "(reuse) the replacement is a single fresh row owned by the claimant");
        const auto replaced = rows_of(database);
        check(delete_character(a, original.id).status_code() == ics_common::ICS_STATUS_CODE_ERROR_CHARACTER_REC_NOT_FOUND &&
                  rows_of(database) == replaced && rig.hook_calls == hooks + 1,
              "(reuse) a stale delete cannot remove the replacement or fire another hook");
        check(!name_available(a, name) && !name_available(b, reclaimed) &&
                  create(a, name).status == ics_common::ICS_STATUS_CODE_ERROR_EXISTING_NAME_FOUND &&
                  create(b, reclaimed).status == ics_common::ICS_STATUS_CODE_ERROR_EXISTING_NAME_FOUND && rows_of(database) == replaced,
              "(reuse) live-name uniqueness still holds after reclamation");
        check(delete_character(claimant, replacement.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS &&
                  delete_character(b, elsewhere.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS,
              "(reuse) both worlds are cleaned up");
    }

    // The former owner has no priority: the unique index arbitrates two accounts claiming a released name.
    const auto original = create(a, "ReuseRace");
    check(original.status == ics_common::ICS_STATUS_CODE_SUCCESS &&
              delete_character(a, original.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS,
          "(reuse) the contested name is released");
    std::atomic<int> won{0}, clashed{0}, failed{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> racers;
    for (const std::string* token : {&alice_token, &bob_token}) {
        racers.emplace_back([&, token] {
            try {
                Conv conv(rig);
                conv.open(*token);
                while (!start.load()) std::this_thread::yield();
                const auto made = create(conv, token == &alice_token ? "ReuseRace" : "rEUSErACE");
                if (made.status == ics_common::ICS_STATUS_CODE_SUCCESS) ++won;
                else if (made.status == ics_common::ICS_STATUS_CODE_ERROR_EXISTING_NAME_FOUND) ++clashed;
                else ++failed;
                conv.finish();
            } catch (const std::exception&) { ++failed; }
        });
    }
    start = true;
    for (auto& racer : racers) racer.join();
    check(won == 1 && clashed == 1 && failed == 0 &&
              count(database, "select count(*) from player.characters where lower(name) = 'reuserace' and world_id = $1", {kWorld}) == 1,
          "(reuse) two claims after deletion produce one winner and one 227, never duplicates");
    for (const auto& id : characters.list_for(alice_hex))
        check(delete_character(a, id.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS, "(reuse) Alice's race cleanup");
    for (const auto& id : characters.list_for(bob_hex))
        check(delete_character(b, id.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS, "(reuse) Bob's race cleanup");
    a.finish();
    b.finish();
    std::cout << "  [ok] (reuse) four account/case combinations, foreign/stale deletes, other-world isolation, live uniqueness and post-delete race\n";
}

}  // namespace

int main() {
    const char* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "test_character_ownership: skipped (set AOC_DATABASE_URL to run it)\n";
        return 0;
    }
    try {
        const aoc::test::OwnDatabase owned(url, "aoc_test_character_ownership", aoc::test::OwnDatabase::Mode::Empty);
        Database database(owned.url(), 10);
        migration_74(database);

        aoc::accounts::AccountStore store(database);
        aoc::accounts::RateConfig no_limit;   // every stream of the test comes from 127.0.0.1: the per-address gate is not what is measured here
        no_limit.bind_per_ip_per_min = 1000000;
        no_limit.bind_burst = 1000000;
        const GameTokenResolver resolver(database, no_limit);
        const auto alice = open_launch(database, store, "Alice_Own");
        const auto bob = open_launch(database, store, "Bob_Own");
        const std::string alice_token = issue_game_token(store, alice), bob_token = issue_game_token(store, bob);
        const std::string alice_hex = alice.hex(), bob_hex = bob.hex();
        check(alice_hex.size() == 32 && alice_hex != bob_hex, "two accounts, 32 hex digits each");

        store_rules(database, alice, bob);
        name_reuse_rules(database, resolver, alice_token, bob_token, alice_hex, bob_hex);

        // ---- (c) the lobby, two accounts at once ----
        {
            CharacterStore characters(database);
            Rig rig(database, &resolver, true);
            Conv a(rig), b(rig);
            check(mini_records(a.open(alice_token)).empty() && mini_records(b.open(bob_token)).empty(), "(c) nobody has a character yet");

            const auto aria = create(a, "Aria", kWorld, "Mage");
            const auto bram = create(b, "Bram", kWorld, "Tank");
            check(aria.status == ics_common::ICS_STATUS_CODE_SUCCESS && bram.status == ics_common::ICS_STATUS_CODE_SUCCESS &&
                      !aria.id.empty() && !bram.id.empty() && aria.id != bram.id, "(c) each creates a character");
            const auto row = characters.owned(aria.id, alice_hex);
            check(row && row->name == "Aria" && row->account == alice_hex && !characters.owned(aria.id, bob_hex),
                  "(c) the new row's owner is the caller's account");

            // Everything a stream is told comes from the database, for its own account.
            check(listed_names(a) == std::vector<std::string>{"Aria"} && listed_names(b) == std::vector<std::string>{"Bram"},
                  "(c) GetCharacters: each stream lists only its own");
            check(world_count(a) == 1 && world_count(b) == 1, "(c) GetWorlds counts the caller's characters only");
            {
                Conv again(rig);
                check(mini_records(again.open(alice_token)) == std::vector<std::string>{"Aria"}, "(c) a new stream's SessionRequest mini-records: only Alice's");
                again.finish();
            }

            // A character that is not the caller's: Select, CanDelete, Delete and Play answer 239 exactly as for a missing id,
            // and no row, no ticket and no hook moves.
            const auto rows_before = rows_of(database);
            const std::string missing = "ffffffffffffffffffffffffffffffff";
            const auto refused = ics_common::ICS_STATUS_CODE_ERROR_CHARACTER_REC_NOT_FOUND;
            for (const auto& [what, ask] : std::vector<std::pair<std::string, std::function<Wrapper(Conv&, const std::string&)>>>{
                     {"Select", select_character}, {"CanDelete", can_delete}, {"Delete", delete_character}, {"Play", play_character}}) {
                const auto theirs = ask(a, bram.id);
                const auto nobodys = ask(a, missing);
                check(theirs.status_code() == refused, "(c) " + what + " of somebody else's character is 239");
                check(same_answer(theirs, nobodys), "(c) " + what + ": somebody else's and a missing id are one answer (no existence oracle)");
                check(theirs.message_data().empty(), "(c) " + what + ": the refusal carries no character");
            }
            check(rows_of(database) == rows_before, "(c) the refusals changed no row");
            check(rig.hook_calls == 0, "(c) and fired no deleting hook");
            check(rig.service.entry_tickets().size() == 0, "(c) and issued no ticket");
            // The streams are still bound and well.
            check(select_character(a, aria.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS &&
                      can_delete(b, bram.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS,
                  "(c) Select and CanDelete work for the owner");

            // Play: the owner's ticket carries the owner's account.
            {
                const auto granted = play_character(a, aria.id);
                check(granted.status_code() == ics_common::ICS_STATUS_CODE_ACKNOWLEDGED, "(c) Play of an own character is granted");
                const auto token = play_token(a);
                check(rig.service.entry_tickets().challenge(token, aria.id, alice_hex) == EntryTickets::Check::Ok &&
                          rig.service.entry_tickets().challenge(token, aria.id, bob_hex) == EntryTickets::Check::WrongAccount,
                      "(c) the ticket is Alice's, for Alice's character");
            }

            // CheckCharacterName: a real lookup, any case, within the world.
            check(!name_available(b, "ARIA") && !name_available(b, "aria") && name_available(b, "Free_Name") &&
                      name_available(b, "Aria", kOtherWorld) && !name_available(a, "Aria"),
                  "(c) CheckCharacterName: taken in any case in the world, free elsewhere, free when unused");

            // The name clash: 227, nothing written; another world is fine.
            {
                const auto before = rows_of(database);
                check(create(b, "aRIA").status == ics_common::ICS_STATUS_CODE_ERROR_EXISTING_NAME_FOUND, "(c) a name clash (other case, same world) is 227");
                check(rows_of(database) == before, "(c) the refused create wrote nothing");
                const auto elsewhere = create(b, "Aria", kOtherWorld);
                check(elsewhere.status == ics_common::ICS_STATUS_CODE_SUCCESS, "(c) the same name in another world is fine");
                check(world_count(b) == 1 && listed_names(b, kOtherWorld) == std::vector<std::string>{"Aria"}, "(c) and counts in its own world");
                check(delete_character(b, elsewhere.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS && rig.hook_calls == 1,
                      "(c) the owner deletes (the hook hears of exactly that one)");
            }

            // The cap: Alice holds 8, the 9th is 228; Bob can still create.
            for (int i = 1; i < 8; ++i)
                check(create(a, "Alt" + std::to_string(i)).status == ics_common::ICS_STATUS_CODE_SUCCESS, "(c) Alice's character no. " + std::to_string(i + 1));
            {
                const auto before = rows_of(database);
                check(create(a, "TheNinth").status == ics_common::ICS_STATUS_CODE_ERROR_CHARACTER_COUNT_CHECK_FAILED, "(c) the 9th character is 228");
                check(rows_of(database) == before && characters.list_for(alice_hex).size() == 8, "(c) the refused create wrote nothing");
                check(create(b, "Bram_Two").status == ics_common::ICS_STATUS_CODE_SUCCESS, "(c) the cap is per account: Bob still creates");
                check(delete_character(a, "ffffffffffffffffffffffffffffffff").status_code() == refused, "(c) a delete of a missing id is 239");
                const auto alt = characters.list_for(alice_hex)[7];
                check(delete_character(a, alt.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS && characters.list_for(alice_hex).size() == 7,
                      "(c) deleting one gives the place back");
                check(create(a, "TheNinth").status == ics_common::ICS_STATUS_CODE_SUCCESS, "(c) and a new one fits");
            }
            check(delete_character(b, aria.id).status_code() == refused && characters.owned(aria.id, alice_hex), "(c) Bob cannot delete Alice's character, which stays");

            // Two accounts racing for one free name: Alice frees a place first (she holds 8), then both create "Contested" at once.
            // The unique index decides: exactly one winner, the other is told 227, never two characters of that name in the world.
            {
                const auto alt = characters.list_for(alice_hex)[1];
                check(delete_character(a, alt.id).status_code() == ics_common::ICS_STATUS_CODE_SUCCESS, "(c) Alice frees a place");
                std::atomic<int> won{0}, clashed{0}, other{0};
                std::vector<std::thread> racers;
                for (const std::string* token : {&alice_token, &bob_token}) {
                    racers.emplace_back([&, token] {
                        try {
                            Conv conv(rig);
                            conv.open(*token);
                            const auto made = create(conv, "Contested");
                            if (made.status == ics_common::ICS_STATUS_CODE_SUCCESS) ++won;
                            else if (made.status == ics_common::ICS_STATUS_CODE_ERROR_EXISTING_NAME_FOUND) ++clashed;
                            else ++other;
                            conv.finish();
                        } catch (const std::exception&) {
                            ++other;
                        }
                    });
                }
                for (auto& racer : racers) racer.join();
                check(won == 1 && clashed == 1 && other == 0 &&
                          count(database, "select count(*) from player.characters where lower(name) = 'contested' and world_id = $1", {kWorld}) == 1,
                      "(c) two accounts racing for one name: one winner, one 227");
            }

            // A reload: ownership is in the database, not in the service.
            a.finish();
            b.finish();
        }
        {
            CharacterStore characters(database);
            Rig reloaded(database, &resolver, true);
            Conv a(reloaded), b(reloaded);
            a.open(alice_token);
            b.open(bob_token);
            const auto alice_names = listed_names(a), bob_names = listed_names(b);
            check(alice_names.size() == characters.list_for(alice_hex).size() && alice_names.size() >= 7 &&
                      std::find(alice_names.begin(), alice_names.end(), "Aria") != alice_names.end() &&
                      std::find(alice_names.begin(), alice_names.end(), "Bram") == alice_names.end() &&
                      std::find(bob_names.begin(), bob_names.end(), "Aria") == bob_names.end() &&
                      std::find(bob_names.begin(), bob_names.end(), "Bram") != bob_names.end(),
                  "(c) after a restart of the service each account still sees only its own");
            a.finish();
            b.finish();
        }
        std::cout << "  [ok] (c) the lobby: lists, counts, select, can-delete, delete and play are the caller's own; 239/228/227; no row, hook or ticket moved on a refusal\n";

        // ---- (c2) the development account (AOC_AUTH=allow) ----
        {
            CharacterStore characters(database);
            Rig rig(database, nullptr, false);
            Conv dev(rig);
            check(mini_records(dev.open("")).empty(), "(c2) the development account does not see Alice's or Bob's characters");
            check(create(dev, "Aria").status == ics_common::ICS_STATUS_CODE_SUCCESS, "(c2) the development account is exempt from the name clash");
            check(name_available(dev, "Aria") && name_available(dev, "Bram"), "(c2) and every name is available to it");
            check(listed_names(dev) == std::vector<std::string>{"Aria"} && world_count(dev) == 1, "(c2) it lists and counts only its own");
            const auto mine = characters.list_for(kDev);
            check(mine.size() == 1 && mine[0].account == kDev, "(c2) the row is the development account's");
            const auto alice_row = characters.list_for(alice_hex)[0];
            check(select_character(dev, alice_row.id).status_code() == ics_common::ICS_STATUS_CODE_ERROR_CHARACTER_REC_NOT_FOUND &&
                      delete_character(dev, alice_row.id).status_code() == ics_common::ICS_STATUS_CODE_ERROR_CHARACTER_REC_NOT_FOUND && rig.hook_calls == 0,
                  "(c2) and cannot touch a real account's character");
            // A real account sees no dev row under that name as a clash (the dev rows are outside the index).
            check(characters.list_for(alice_hex).size() >= 7, "(c2) Alice's list is unchanged");
            dev.finish();
            for (const auto& c : characters.list_for(kDev)) characters.remove(c.id);
        }
        std::cout << "  [ok] (c2) AOC_AUTH=allow: the development account sees and touches only its own, and is exempt from the name clash\n";

        // ---- (c3) what a create may carry (world, name, blob), the two ids of the local world, the development account's cap, !setgm ----
        {
            CharacterStore characters(database);
            const auto carol = open_launch(database, store, "Carol_Own");
            const auto dave = open_launch(database, store, "Dave_Own");
            const std::string carol_token = issue_game_token(store, carol), dave_token = issue_game_token(store, dave);
            Rig rig(database, &resolver, true);
            Conv c(rig), d(rig);
            c.open(carol_token);
            d.open(dave_token);
            constexpr auto kBadWorld = ics_common::ICS_STATUS_CODE_ERROR_WORLD_CONFIG_REC_NOT_FOUND;
            constexpr auto kBadName = ics_common::ICS_STATUS_CODE_ERROR_INVALID_REQUEST;
            constexpr auto kBadBlob = ics_common::ICS_STATUS_CODE_ERROR_REQUEST_FAILED;

            check(create(c, "Nowhere", "no-such-world").status == kBadWorld && create(c, "Nowhere", "").status == kBadWorld,
                  "(c3) a world the server does not advertise is refused (243), the empty one too");
            for (const std::string& name : {std::string(), std::string(aoc::storage::pg::kMaxCharacterNameBytes + 1, 'n'), std::string("bad\nname"),
                                            std::string(" lead"), std::string("trail "), std::string("del\x7f"), std::string("c1\xc2\x85x")})
                check(create(c, name).status == kBadName, "(c3) the name '" + std::to_string(name.size()) + " bytes' is refused (204)");
            check(create(c, std::string(aoc::storage::pg::kMaxCharacterNameBytes, 'N')).status == ics_common::ICS_STATUS_CODE_SUCCESS,
                  "(c3) a name of the largest allowed length is created");
            check(create(c, "G\xc3\xbcnther").status == ics_common::ICS_STATUS_CODE_SUCCESS, "(c3) a UTF-8 name is fine");
            check(aoc::storage::pg::valid_character_name("A") && !aoc::storage::pg::valid_character_name(""), "(c3) valid_character_name at its edges");
            check(create_raw(c, "BigBlob", kWorld, aoc::storage::pg::kMaxCreateInfoBytes + 1) == kBadBlob &&
                      create_raw(c, "BigBlob2", kWorld, 1024u * 1024u) == kBadBlob,
                  "(c3) a creation blob over 4 x 6631 bytes is refused (205), before anything is decoded or stored");
            check(count(database, "select count(*) from player.characters where lower(name) in ('nowhere', 'bigblob', 'bigblob2')") == 0 &&
                      characters.list_for(carol.hex()).size() == 2,
                  "(c3) none of the refused creates wrote a row");

            // The two ids of the local world are one world: one stored spelling, one name index.
            constexpr const char* kLegacy = "aoc-emu-useast2-local";
            check(create(c, "Twinky", kLegacy).status == ics_common::ICS_STATUS_CODE_SUCCESS, "(c3) a create under the legacy local world id");
            check(count(database, "select count(*) from player.characters where name = 'Twinky' and world_id = $1", {kWorld}) == 1,
                  "(c3) is stored under the canonical id");
            check(create(d, "TWINKY", kWorld).status == ics_common::ICS_STATUS_CODE_ERROR_EXISTING_NAME_FOUND,
                  "(c3) the same name under the other alias collides (227)");
            check(!name_available(d, "twinky", kLegacy) && !name_available(d, "twinky", kWorld) && name_available(d, "Twinky2", kLegacy),
                  "(c3) CheckCharacterName agrees under both ids");
            check(create(d, "Twinky", kLegacy).status == ics_common::ICS_STATUS_CODE_ERROR_EXISTING_NAME_FOUND, "(c3) and the legacy id collides with itself");
            c.finish();
            d.finish();
            for (const auto& row : characters.list_for(carol.hex())) characters.remove(row.id);
            for (const auto& row : characters.list_for(dave.hex())) characters.remove(row.id);

            // The development account is shared by every tokenless dev client: the cap of 8 does not apply to it.
            for (int i = 0; i < 10; ++i)
                check(characters.add_within(record_of("devcap_" + std::to_string(i), "DevCap" + std::to_string(i), kDev), 8) == CharacterStore::Added::Created,
                      "(c3) the development account is not capped");
            check(characters.list_for(kDev).size() == 10, "(c3) all ten are there");
            for (const auto& row : characters.list_for(kDev)) characters.remove(row.id);

            // !setgm: a name that more than one character carries is refused, nothing is written; a unique one changes exactly its row.
            characters.save(record_of("gm_1", "Samename", kDev, 1, kWorld));
            characters.save(record_of("gm_2", "SAMENAME", kDev, 1, kOtherWorld));
            characters.save(record_of("gm_3", "Solo", kDev, 1, kWorld));
            const auto ambiguous = characters.set_game_master_named("samename", true);
            check(ambiguous.ambiguous == 2 && ambiguous.changed.empty() && count(database, "select count(*) from player.characters where game_master") == 0,
                  "(c3) !setgm of a name two characters carry is refused with the count, and changes nothing");
            const auto unique = characters.set_game_master_named("SOLO", true);
            check(unique.ambiguous == 0 && unique.changed == std::vector<std::string>{"Solo"} &&
                      count(database, "select count(*) from player.characters where game_master and id = 'gm_3'") == 1 &&
                      count(database, "select count(*) from player.characters where game_master") == 1,
                  "(c3) !setgm of a unique name changes exactly that row");
            check(characters.set_game_master_named("nobody", true).changed.empty(), "(c3) and an unknown name changes nothing");
            check(characters.set_game_master_named("all", false).changed.size() == 1, "(c3) 'all' still works");
            // CharacterStore::named, the one lookup of a character by name (!setgm above, !setmayor): case-insensitive, the
            // stored spelling back, two rows for a name two worlds share, none for an unknown or an empty name.
            const auto solo = characters.named("sOLO");
            check(solo.size() == 1 && solo.front().id == "gm_3" && solo.front().name == "Solo",
                  "(c3) named finds a character whatever the case of the name, with its stored spelling");
            const auto twins = characters.named("SameName");
            std::set<std::string> twin_ids;
            for (const auto& twin : twins) twin_ids.insert(twin.id);
            const std::set<std::string> both_twins = {"gm_1", "gm_2"};
            check(twins.size() == 2 && twin_ids == both_twins, "(c3) named returns both rows of a name two worlds share");
            check(characters.named("nobody").empty() && characters.named("").empty(), "(c3) named of an unknown or an empty name is empty");
            for (const auto& id : {"gm_1", "gm_2", "gm_3"}) characters.remove(id);
        }
        std::cout << "  [ok] (c3) world, name and blob bounds; the two local world ids collide on a name; the development account is uncapped; !setgm refuses an ambiguous name\n";

        // ---- (d) the profile of a connection ----
        {
            CharacterStore characters(database);
            for (const auto& c : characters.list_for(alice_hex)) characters.remove(c.id);
            for (const auto& c : characters.list_for(bob_hex)) characters.remove(c.id);
            Rig rig(database, &resolver, true);
            Conv a(rig), b(rig);
            a.open(alice_token);
            b.open(bob_token);
            const auto mage = create(a, "Mira_Mage", kWorld, "Mage");
            const auto tank = create(b, "Tomas_Tank", kWorld, "Tank");
            check(mage.status == ics_common::ICS_STATUS_CODE_SUCCESS && tank.status == ics_common::ICS_STATUS_CODE_SUCCESS, "(d) two characters of two classes");

            aoc::players::ProfileSlot slot_a, slot_b;   // two connections' ClientState::profile
            const auto& first = slot_a.of(mage.id, characters);
            check(first.name == "Mira_Mage" && first.archetype_id == archetype_name_to_id("Mage") &&
                      first.customization_json == customization_of("Mira_Mage", "Mage"),
                  "(d) a connection's profile is its character's: name, class and the customization JSON");
            const auto& second = slot_b.of(tank.id, characters);
            check(second.name == "Tomas_Tank" && second.archetype_id == archetype_name_to_id("Tank") &&
                      second.customization_json == customization_of("Tomas_Tank", "Tank"),
                  "(d) the other connection's is its own");
            check(slot_a.of(mage.id, characters).name == "Mira_Mage" && slot_b.of(tank.id, characters).name == "Tomas_Tank",
                  "(d) interleaved reads never mix the two");

            const auto statements = database.statements();
            for (int i = 0; i < 50; ++i) {
                slot_a.of(mage.id, characters);
                slot_b.of(tank.id, characters);
            }
            check(database.statements() == statements, "(d) a profile is read once, never per call or per tick");

            check(slot_a.of(tank.id, characters).name == "Tomas_Tank" && database.statements() > statements,
                  "(d) a record reused for another character reads that character");
            aoc::players::ProfileSlot ticketless;
            const auto before_ticketless = database.statements();
            check(ticketless.of("", characters).name.empty() && ticketless.of("", characters).archetype_id == 0 &&
                      database.statements() == before_ticketless,
                  "(d) a connection without a ticketed character has an empty profile and reads nothing");
            check(ticketless.of("ffffffffffffffffffffffffffffffff", characters).name.empty(), "(d) an unknown id is an empty profile");

            // Concurrent logins: two threads, each resolving its own slot many times.
            std::atomic<int> wrong{0};
            std::vector<std::thread> logins;
            for (const auto& [id, name] : {std::pair<std::string, std::string>{mage.id, "Mira_Mage"}, {tank.id, "Tomas_Tank"}})
                logins.emplace_back([&, id = id, name = name] {
                    try {
                        for (int i = 0; i < 20; ++i) {
                            aoc::players::ProfileSlot slot;
                            if (slot.of(id, characters).name != name) ++wrong;
                        }
                    } catch (const std::exception&) {
                        ++wrong;
                    }
                });
            for (auto& login : logins) login.join();
            check(wrong == 0, "(d) two connections logging in at the same time each get their own profile");
            a.finish();
            b.finish();
        }
        std::cout << "  [ok] (d) the profile: its own character's name, class and customization; read once; no mixing between connections\n";
    } catch (const std::exception& error) {
        std::cerr << "test_character_ownership FAILED: " << error.what() << "\n";
        return 1;
    }
    std::cout << "test_character_ownership: ok\n";
    return 0;
}
