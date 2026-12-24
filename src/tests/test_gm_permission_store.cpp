#undef NDEBUG
#include "features/gm_tools/data/permissions.h"
#include "features/gm_tools/storage/gm_moderation_store.h"
#include "features/accounts/data/session_token.h"
#include "features/accounts/storage/account_store.h"
#include "storage/postgres/schema.h"
#include "tests/pg_test_schema.h"

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <iostream>

namespace {
using namespace aoc::storage::pg;
using namespace aoc::gm_tools;
using Json = nlohmann::json;
std::string account(int digit) {
    const auto value = std::to_string(digit);
    return std::string(32 - value.size(), '0') + value;
}
void expect_error(const Json& result, const char* code) {
    assert(result.at("ok") == false && result.at("code") == code);
}
}

int main() {
    const auto* url = std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) {
        std::cout << "SKIP: GM account permissions need AOC_DATABASE_URL\n";
        return 0;
    }
    aoc::test::OwnDatabase own(url, "aoc_test_gm_permissions", aoc::test::OwnDatabase::Mode::Empty);
    Database database(own.url());
    std::vector<Migration> before;
    for (const auto& migration : migrations()) if (migration_module_of(migration) == "core" && migration.version < 109) before.push_back(migration);
    assert(apply_schema(database, before) == 108);
    const std::string gm(32, 'a'), player(32, 'b'), fresh(32, 'c'), staff(32, 'd'), delegated(32, 'e');
    {
        auto session = database.session();
        const std::vector<std::string> names{"admin_test", "moderator_test", "support_test", "gm_test", "player_test", "fresh_test", "staff_test", "delegated_test"};
        for (int digit = 2; digit <= 9; ++digit)
            session.exec("insert into account.accounts(id,username,password_hash,status,is_admin,is_moderator,is_support)"
                         " values($1::uuid,$2,'not-a-hash','active',$3::boolean,$4::boolean,$5::boolean)",
                         {account(digit), names[digit - 2], digit == 2 ? "true" : "false", digit == 3 ? "true" : "false",
                          digit == 4 || digit == 8 ? "true" : "false"});
        for (int digit : {10, 11})
            session.exec("insert into account.accounts(id,username,password_hash,status,devtool_role) values($1::uuid,$2,'not-a-hash','active',$3)",
                {account(digit), "hosted_" + std::to_string(digit), digit == 10 ? "gm" : "admin"});
        const auto add = [&](const std::string& id, int digit, bool master) {
            session.exec("insert into player.characters(id,name,account_id,game_master) values($1,$1,$2,$3::boolean)",
                         {id, account(digit), master ? "true" : "false"});
        };
        add(gm, 5, true);
        add(player, 6, false);
        add(fresh, 7, false);
        add(staff, 8, false);
        add(delegated, 9, false);
    }
    assert(apply_schema(database) == 233);
    PermissionService service(database);
    GmModerationStore moderation(database);
    assert(service.active_policy(account(2))->role == "admin");
    assert(service.active_policy(account(3))->role == "moderator");
    assert(service.active_policy(account(4))->role == "investigator");
    assert(service.active_policy(account(5))->role == "gm");
    assert(service.active_policy(account(6))->role == "viewer");
    assert(service.active_policy(account(10))->role == "gm");
    assert(service.active_policy(account(11))->role == "admin");
    assert(service.active_policy(account(6))->revision == 0);
    assert(service.active_policy(account(6))->username == "player_test");
    assert(!service.active_policy("local"));
    assert(!service.active_policy(account(0)));
    assert(!service.allows(account(6), "items.give"));
    assert(service.allows(account(2), "investigate.sessions"));
    for (const auto digit : {3, 4, 5, 6, 10}) assert(!service.allows(account(digit), "investigate.sessions"));
    {
        auto session = database.session();
        session.exec("update player.characters set game_master=true where id=$1", {fresh});
    }
    // Flipping a new avatar's GM flag does not mint account powers after the one-time migration.
    assert(service.active_policy(account(7))->role == "viewer");
    assert(!service.command_allowed(account(7), "!giveitem 1"));
    assert(!service.request_allowed(account(7), "console", {{"op", "player.set_hidden"}}));

    // Keep SQL's security-definer role expansion identical to C++ for every preset, override and denial.
    for (const auto& role : permission_roles()) {
        for (int variant = 0; variant < 3; ++variant) {
            PermissionPolicy policy;
            policy.role = role;
            if (variant) policy.allow = {"movement.fly", "access.manage", "items.give", "chat.read", "chat.read_private", "chat.send", "investigate.sessions", "unknown.power"};
            if (variant == 2) policy.deny = {"movement.fly", "access.manage", "moderate.ban", "investigate.logs", "chat.read", "chat.read_private", "chat.send", "investigate.sessions"};
            auto session = database.session();
            const auto row = session.exec("select to_jsonb(account.gm_effective_capabilities($1,"
                "array(select jsonb_array_elements_text($2::jsonb)),array(select jsonb_array_elements_text($3::jsonb))))",
                {role, Json(policy.allow).dump(), Json(policy.deny).dump()});
            assert(Json::parse(row.text(0, 0)).get<std::vector<std::string>>() == effective_capabilities(policy));
        }
    }
    expect_error(service.view(std::string(1000, 'a')), "bad_params");
    expect_error(service.save("gm_test", "admin", {"made.up"}, {}, 1, account(2)), "bad_params");
    expect_error(service.save("gm_test", "admin", {}, {}, 1, account(6)), "forbidden");
    expect_error(service.save("admin_test", "viewer", {}, {}, 1, account(2)), "forbidden");
    auto saved = service.save("gm_test", "gm", {}, {"player.vitals"}, 1, account(2));
    assert(saved.at("ok") == true && saved.at("permissions").at("revision") == 2);
    assert(service.command_allowed(account(5), "!giveitem 1"));
    for (const auto* line : {"!heal", "!hurt 1", "!stat health 0", "!stat mana 0", "!stat stamina 0", "!giveitem 1; heal"})
        assert(!service.command_allowed(account(5), line));
    assert(!service.request_allowed(account(5), "character", {{"operation", "set_health"}}));
    expect_error(service.save("gm_test", "admin", {}, {}, 1, account(2)), "conflict");
    saved = service.save("gm_test", "viewer", {}, {}, 2, account(2));
    assert(saved.at("ok") == true);
    assert(!service.command_allowed(account(5), "!giveitem 1")); // no permission cache to leave a revocation stale
    const auto modes = service.retain_modes(account(5), true, {true, true, true, false, true});
    assert(!modes.hidden && !modes.fly && !modes.god && modes.chased && !modes.unnoticed);
    assert(service.save("delegated_test", "viewer", {"items.give"}, {}, 0, account(2)).at("ok") == true);
    assert(service.allows(account(9), "items.give"));
    assert(!service.allows(account(9), "movement.fly"));
    const auto view = service.view("PLAYER_TEST");
    assert(view.at("policy").at("users").at("player_test").at("effective").empty());
    {
        auto session = database.session();
        bool refused = false;
        try {
            session.exec("select account.gm_permissions_save('player_test','viewer','[\"unknown\"]','[]',0,$1::uuid)", {account(2)});
        } catch (const DatabaseError& error) { refused = error.is("22023"); }
        assert(refused);
        assert(session.exec("select count(*) from account.events where kind='gm_permissions_changed' and actor='account:admin_test'").integer(0, 0) == 3);
    }

    // Chat reading and sending can be delegated separately, and a later request sees revocation immediately.
    assert(service.save("delegated_test", "viewer", {"items.give", "chat.read"}, {}, 1, account(2)).at("ok") == true);
    assert(service.request_allowed(account(9), "console", {{"op", "chat.list"}}));
    assert(!service.request_allowed(account(9), "console", {{"op", "chat.send"}}));
    assert(service.save("delegated_test", "viewer", {"items.give", "chat.send"}, {}, 2, account(2)).at("ok") == true);
    assert(!service.request_allowed(account(9), "console", {{"op", "chat.list"}}));
    assert(service.request_allowed(account(9), "console", {{"op", "chat.send"}}));
    assert(service.save("delegated_test", "viewer", {"items.give", "chat.read", "chat.send"}, {"chat.send"}, 3, account(2)).at("ok") == true);
    assert(service.request_allowed(account(9), "console", {{"op", "chat.list"}}));
    assert(!service.request_allowed(account(9), "console", {{"op", "chat.send"}}));
    assert(service.save("delegated_test", "viewer", {"items.give", "chat.read", "chat.send"}, {"chat.read"}, 4, account(2)).at("ok") == true);
    assert(!service.request_allowed(account(9), "console", {{"op", "chat.list"}}));
    assert(service.request_allowed(account(9), "console", {{"op", "chat.send"}}));
    assert(service.save("delegated_test", "viewer", {"items.give"}, {}, 5, account(2)).at("ok") == true);
    assert(!service.request_allowed(account(9), "console", {{"op", "chat.list"}}));
    assert(!service.request_allowed(account(9), "console", {{"op", "chat.send"}}));
    assert(service.save("delegated_test", "viewer", {"items.give", "chat.read_private"}, {}, 6, account(2)).at("ok") == true);
    assert(service.allows(account(9), "chat.read_private"));
    assert(!service.request_allowed(account(9), "console", {{"op", "chat.list"}})); // private investigation never replaces the read gate
    assert(service.save("delegated_test", "viewer", {"items.give", "chat.read", "chat.read_private"}, {}, 7, account(2)).at("ok") == true);
    assert(service.request_allowed(account(9), "console", {{"op", "chat.list"}}));
    assert(service.allows(account(9), "chat.read_private"));
    assert(service.save("delegated_test", "viewer", {"items.give", "chat.read", "chat.read_private"}, {"chat.read_private"}, 8, account(2)).at("ok") == true);
    assert(service.request_allowed(account(9), "console", {{"op", "chat.list"}}));
    assert(!service.allows(account(9), "chat.read_private"));
    assert(service.save("delegated_test", "viewer", {"items.give", "chat.read", "chat.read_private"}, {"chat.read"}, 9, account(2)).at("ok") == true);
    assert(!service.request_allowed(account(9), "console", {{"op", "chat.list"}}));
    assert(service.allows(account(9), "chat.read_private"));
    assert(service.save("delegated_test", "viewer", {"items.give"}, {}, 10, account(2)).at("ok") == true);
    assert(!service.allows(account(9), "chat.read_private"));
    // Migration 227: gm_permissions_save accepts every capability in capabilities(), including names.manage, commands.dev, and chat.staff.
    assert(service.save("delegated_test", "viewer", {"items.give", "names.manage", "commands.dev"}, {"chat.staff"}, 11, account(2)).at("ok") == true);
    assert(service.allows(account(9), "names.manage") && service.allows(account(9), "commands.dev") && !service.allows(account(9), "chat.staff"));
    assert(service.save("delegated_test", "viewer", {"items.give", "chat.staff"}, {"names.manage", "commands.dev"}, 12, account(2)).at("ok") == true);
    assert(service.allows(account(9), "chat.staff") && !service.allows(account(9), "names.manage") && !service.allows(account(9), "commands.dev"));
    assert(service.save("delegated_test", "viewer", {"items.give"}, {}, 13, account(2)).at("ok") == true);

    // A moderator has no character at all, but their authenticated account can moderate normal players.
    assert(moderation.moderate_as_account(account(3), player, "kick", 0, "warning") == "ok");
    // Migration 154: the console's ban bans the player's devices, its unban lifts them.
    database.session().exec("insert into account.devices(account_id,kind,hash) values($1::uuid,'ue_machine_id',sha256('gm-test'::bytea))", {account(6)});
    const auto device_bans = [&] {
        return database.session().exec("select count(*) from account.device_bans where hash=sha256('gm-test'::bytea) and actor='account:moderator_test'").integer(0, 0);
    };
    assert(moderation.moderate_as_account(account(3), player, "banned", 0, "confirmed abuse") == "ok");
    assert(device_bans() == 1);
    assert(moderation.moderate_as_account(account(6), player, "active", 0, "forged GM actor") == "forbidden");
    assert(moderation.moderate_as_account(account(3), player, "active", 0, "appeal accepted") == "ok");
    assert(device_bans() == 0);
    assert(moderation.moderate_as_account(account(3), fresh, "banned", 0, "protected GM") == "protected");
    assert(moderation.moderate_as_account(account(3), staff, "banned", 0, "protected staff") == "protected");
    assert(moderation.moderate_as_account(account(3), delegated, "banned", 0, "protected granted powers") == "protected");
    assert(service.save("moderator_test", "moderator", {}, {"moderate.ban"}, 1, account(2)).at("ok") == true);
    assert(moderation.moderate_as_account(account(3), player, "banned", 0, "revoked ban power") == "forbidden");
    assert(moderation.moderate_as_account(account(3), player, "suspended", 10, "review") == "ok");
    {
        auto session = database.session();
        assert(session.exec("select count(*) from account.events where actor='account:moderator_test' and kind='banned'").integer(0, 0) == 1);
        assert(session.exec("select count(*) from account.events where actor='account:moderator_test' and kind='gm_kick'").integer(0, 0) == 1);
        session.exec("update account.accounts set status='banned' where id=$1::uuid", {account(3)});
    }
    assert(!service.active_policy(account(3)));
    assert(moderation.moderate_as_account(account(3), player, "active", 0, "revoked account") == "forbidden");
    {
        auto session = database.session();
        session.exec("update account.accounts set status='suspended',status_until=now()-interval '1 second' where id=$1::uuid", {account(3)});
    }
    assert(service.active_policy(account(3)));
    assert(moderation.moderate_as_account(account(3), player, "active", 0, "expired suspension") == "ok");

    // The door's bearer secret alone cannot assert another account's identity.
    const std::string session_id = "00000000-0000-0000-0000-000000000099";
    const auto matches = [&](const std::string& principal, const std::string& hash) {
        auto session = database.session();
        return session.exec("select account.gm_session_matches($1::uuid,$2::bytea,$3::uuid)", {session_id, hash, principal}).boolean(0, 0);
    };
    {
        auto session = database.session();
        session.exec("insert into account.sessions(id,account_id,kind,refresh_hash,expires_at) values($1::uuid,$2::uuid,'web',$3::bytea,now()+interval '1 day')",
                     {session_id, account(3), "\\x0102"});
    }
    assert(matches(account(3), "\\x0102"));
    assert(!matches(account(2), "\\x0102"));
    assert(!matches(account(3), "\\x9999"));
    for (const auto* update : {"kind='launcher'", "kind='web',expires_at=now()-interval '1 second'",
                               "expires_at=now()+interval '1 day',revoked_at=now()"}) {
        auto session = database.session();
        session.exec(std::string("update account.sessions set ") + update + " where id=$1::uuid", {session_id});
        assert(!matches(account(3), "\\x0102"));
    }
    {
        auto session = database.session();
        session.exec("update account.sessions set revoked_at=null where id=$1::uuid", {session_id});
        session.exec("update account.accounts set status='banned' where id=$1::uuid", {account(3)});
    }
    assert(!matches(account(3), "\\x0102"));
    {
        // Real hosted proofs carry no web-session secret and are tied to every current website gate condition.
        aoc::accounts::AccountStore accounts(database);
        const std::string proof = "h1." + std::string(43, 'z');
        const auto hash = aoc::accounts::sha256_bytea(proof);
        const auto reset = [&] {
            auto session = database.session();
            session.exec("delete from account.devtool_proofs");
            session.exec("update account.accounts set status='active',devtool_role='gm',totp_enabled_at=now() where id=$1::uuid", {account(3)});
            session.exec("update account.sessions set kind='web',revoked_at=null,expires_at=now()+interval '1 day',totp_ok_until=now()+interval '15 minutes' where id=$1::uuid", {session_id});
        };
        reset();
        assert(accounts.devtool_proof_issue(account(3), session_id, hash));
        assert(service.session_proof_matches(account(3), "gm", proof));
        assert(service.session_proof_matches(account(3), "admin", proof)); // GM commands with coarse Admin metadata still use exact capabilities
        assert(!service.session_proof_matches(account(2), "admin", proof));
        assert(!service.session_proof_matches(account(3), "admin", "h1." + std::string(43, 'x')));
        assert(!service.session_proof_matches(account(3), "admin", proof + "x"));
        assert(!service.session_proof_matches(account(3), "admin", "h1." + std::string(43, '+')));
        for (const auto* update : {"revoked_at=now()", "expires_at=now()-interval '1 second'",
                                  "totp_ok_until=now()-interval '1 second'", "kind='launcher'"}) {
            reset();
            assert(accounts.devtool_proof_issue(account(3), session_id, hash));
            { auto session = database.session();
              session.exec(std::string("update account.sessions set ") + update + " where id=$1::uuid", {session_id}); }
            assert(!service.session_proof_matches(account(3), "admin", proof));
            assert(!accounts.devtool_proof_issue(account(3), session_id, hash));
        }
        for (const auto* update : {"status='banned'", "devtool_role=null", "devtool_role='viewer'", "totp_enabled_at=null"}) {
            reset();
            assert(accounts.devtool_proof_issue(account(3), session_id, hash));
            { auto session = database.session();
              session.exec(std::string("update account.accounts set ") + update + " where id=$1::uuid", {account(3)}); }
            assert(!service.session_proof_matches(account(3), "admin", proof));
        }
        reset();
        { auto session = database.session(); session.exec("update account.accounts set devtool_role='viewer' where id=$1::uuid", {account(3)}); }
        assert(accounts.devtool_proof_issue(account(3), session_id, hash));
        assert(service.session_proof_matches(account(3), "viewer", proof));
        assert(!service.session_proof_matches(account(3), "gm", proof));
        assert(!service.session_proof_matches(account(3), "admin", proof));
        { auto session = database.session(); session.exec("update account.devtool_proofs set expires_at=now()-interval '1 second'"); }
        assert(!service.session_proof_matches(account(3), "viewer", proof));
        reset();
        assert(!accounts.devtool_proof_issue(account(2), session_id, hash)); // a session from another account cannot vouch for an admin
        assert(accounts.devtool_proof_issue(account(3), session_id, hash));
        accounts.totp_disable(account(3));
        assert(!service.session_proof_matches(account(3), "admin", proof));
        reset();
        assert(accounts.devtool_proof_issue(account(3), session_id, hash));
        { auto session = database.session();
          session.exec("select account.admin_account_totp_reset($1::uuid,'moderator_test')", {account(2)}); }
        assert(!service.session_proof_matches(account(3), "admin", proof));
    }
    {
        auto session = database.session();
        for (const auto* signature : {"account.gm_permissions_of(uuid)", "account.gm_permissions_view(text)",
              "account.gm_permissions_save(text,text,jsonb,jsonb,bigint,uuid)",
              "account.gm_moderate_as_account(uuid,text,text,integer,text)", "account.gm_session_matches(uuid,bytea,uuid)",
              "account.gm_hosted_proof_matches(bytea,uuid,text)"}) {
            const auto row = session.exec("select p.prosecdef,not exists(select 1 from aclexplode(coalesce(p.proacl,acldefault('f',p.proowner))) x"
                " where x.grantee=0 and x.privilege_type='EXECUTE') from pg_proc p where p.oid=$1::regprocedure", {signature});
            assert(row.boolean(0, 0) && row.boolean(0, 1));
            const auto& optional = server_optional_account_functions();
            assert(std::find(optional.begin(), optional.end(), signature) != optional.end());
        }
        session.exec("drop function account.gm_permissions_of(uuid)");
    }
    assert(!service.allows(account(2), "items.give")); // schema outage fails closed, even for an admin
    const auto unavailable = service.retain_modes(account(2), true, {true, true, true, false, true});
    assert(!unavailable.hidden && !unavailable.fly && !unavailable.god && unavailable.chased && !unavailable.unnoticed);
    std::cout << "GM account permissions: migration, parity, revocation, moderation and session proof pass\n";
}
