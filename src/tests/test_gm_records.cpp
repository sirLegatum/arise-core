#undef NDEBUG
#include "features/gm_tools/storage/records_store.h"
#include "storage/postgres/schema.h"
#include "tests/pg_test_schema.h"
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <tuple>

namespace {
using namespace aoc::gm_tools;
using namespace aoc::storage::pg;
using Json = nlohmann::json;
const std::string admin(32,'a'), investigator(32,'b'), viewer(32,'c'), person(32,'d'), other(32,'e'), instance(32,'f');
template<class F> void invalid(F&& run) { bool caught=false; try { run(); } catch (const std::invalid_argument&) { caught=true; } assert(caught); }
}
int main() {
    RecordsQuery q;
    validate_records_query(q);
    q.limit=101; invalid([&]{validate_records_query(q);}); q.limit=50;
    q.search=std::string(129,'x'); invalid([&]{validate_records_query(q);}); q.search="";
    q.cursor="not a cursor"; invalid([&]{validate_records_query(q);}); q.cursor="";
    q.view="sessions"; invalid([&]{validate_records_query(q);}); q.character=person;
    q.cursor="9223372036854775808"; invalid([&]{validate_records_query(q);}); q.cursor="";
    q={};q.view="account_characters";invalid([&]{validate_records_query(q);});
    q.character=person;q.cursor="not an id";invalid([&]{validate_records_query(q);});q.cursor="";
    validate_records_query(q);
    assert(!records_hex_id(std::string(32,'g')) && records_hex_id(person));
    const auto* url=std::getenv("AOC_DATABASE_URL");
    if (!url || !*url) { std::cout<<"SKIP: records database tests need AOC_DATABASE_URL\n"; return 0; }
    aoc::test::OwnDatabase own(url,"aoc_test_gm_records");
    Database database(own.url());
    assert(apply_schema(database) == 233);
    {
        auto s=database.session();
        for (const auto& [id,name,role] : std::vector<std::tuple<std::string,std::string,std::string>>{
                {admin,"records_admin","admin"},{investigator,"records_reader","investigator"},{viewer,"records_viewer","viewer"}}) {
            s.exec("insert into account.accounts(id,username,password_hash,status) values($1::uuid,$2,'fixture','active')",{id,name});
            s.exec("insert into account.gm_permissions(account_id,role) values($1::uuid,$2)",{id,role});
        }
        s.exec("insert into player.characters(id,name,account_id) values($1,'Exact % Name',$2::uuid),($3,'Other',$2::uuid)",{person,viewer,other});
        s.exec("insert into player.characters(id,name,account_id) values($1,'Unrelated Account',$2::uuid)",{std::string(32,'0'),admin});
        s.exec("insert into player.characters(id,name,world_id,account_id) values($1,'OtherWorldName','another-world',$2::uuid)",
            {std::string(32,'1'),admin});
        s.exec("insert into player.characters(id,name) values($1,'DevOnlyName')",{std::string(32,'2')});
        s.exec("insert into item.inventories(character_id) values($1)",{person});
        // Use the checked writer so this fixture creates the same ledger and registry as a real inventory save.
        s.exec("select item.replace_inventory($1,0,'Mage',70,false,$2::jsonb,'pickup')",{person,
            Json::array({{{"container",0},{"bag_slot",0},{"slot",0},{"instance_id",instance},{"item_id","1"},
                           {"variation_id","0"},{"quantity",3}}}).dump()});
        s.exec("insert into player.play_sessions(character_id,started_at,last_seen) values($1,now()-interval '60 seconds',now()),($1,now()-interval '1 day',now()-interval '23 hours')",{person});
        s.exec("insert into account.sessions(id,account_id,kind,refresh_hash,expires_at,created_ip) values('12345678-1234-4234-8234-123456789012',$1::uuid,'web',decode(repeat('01',32),'hex'),now()+interval '1 day','203.0.113.8')",{viewer});
        s.exec("insert into account.events(account_id,kind,ip,actor,detail) values($1::uuid,'refresh_reuse','203.0.113.9','auth','DO NOT EXPOSE SESSION UUID'),($1::uuid,'banned','2001:db8::12','account:records_admin','Botting review')",{viewer});
    }
    RecordsStore store(database);
    q={};q.search="%";
    auto answer=store.read(q,investigator);
    assert(answer.at("rows").size()==1 && answer.at("rows")[0].at("id")==person); // Literal, not an SQL wildcard.
    invalid([&]{store.read(q,viewer);});
    q={};q.limit=1;
    answer=store.read(q,admin); assert(answer.at("rows").size()==1 && answer.at("more")==true);
    q.cursor=answer.at("next"); answer=store.read(q,admin); assert(answer.at("rows").size()==1);
    q={};q.view="character";q.character=person;
    answer=store.read(q,investigator); assert(answer.at("character").at("name")=="Exact % Name");
    assert(!answer.at("character").contains("account_id") && !answer.at("character").contains("create_info_hex"));
    q={};q.view="account_characters";q.character=person;q.limit=1;
    answer=store.read(q,investigator);
    assert(answer.at("target")==person && answer.at("rows").size()==1 && answer.at("more")==true);
    assert(answer.at("rows")[0].at("id")==person && answer.at("rows")[0].at("selected")==true);
    q.cursor=answer.at("next");answer=store.read(q,investigator);
    assert(answer.at("rows").size()==1 && answer.at("rows")[0].at("id")==other && answer.at("rows")[0].at("selected")==false);
    assert(answer.at("more")==false && answer.dump().find("account_id")==std::string::npos && answer.dump().find(viewer)==std::string::npos);
    q.cursor="";q.character=std::string(32,'9');answer=store.read(q,investigator);
    assert(answer.at("rows").empty() && answer.at("more")==false); // Missing characters do not select an account.
    q.character=person;invalid([&]{store.read(q,viewer);});
    q={};q.character=person;
    q.view="inventory";answer=store.read(q,admin);assert(answer.at("rows")[0].at("quantity")==3);
    q.view="ledger";answer=store.read(q,admin);assert(answer.at("rows")[0].at("quantity")=="3");
    q.view="discrepancies";answer=store.read(q,admin);assert(answer.at("rows").empty() && answer.at("scanned")==1);
    q.view="sessions";q.include_addresses=true;q.limit=1;
    answer=store.read(q,investigator);
    assert(answer.at("can_read_addresses")==false && !answer.at("connections")[0].contains("address"));
    assert(answer.at("rows").size()==1 && answer.at("more")==true);
    answer=store.read(q,admin);
    assert(answer.at("can_read_addresses")==true && answer.at("connections")[0].at("address")=="203.0.113.8");
    assert(!answer.at("connections")[0].contains("id") && answer.dump().find("refresh_hash")==std::string::npos);
    q.view="audit";q.limit=100;answer=store.read(q,admin);
    assert(answer.dump().find("DO NOT EXPOSE")==std::string::npos);
    assert(answer.dump().find("Botting review")!=std::string::npos);
    assert(answer.dump().find("2001:db8::12")!=std::string::npos);
    // A name used in another world is available; a case-insensitive collision in this world is not.
    store.audit(admin,person,"rename","Cross-world spelling","requested",{{"value","oThErWoRlDnAmE"}});
    store.audit(admin,person,"rename","Development namespace","requested",{{"value","DevOnlyName"}});
    store.audit(admin,std::string(32,'2'),"rename","Development target","requested",{{"value","Other"}});
    bool rename_conflict=false;
    try {store.audit(admin,person,"rename","Same-world collision","requested",{{"value","oThEr"}});}
    catch(const DatabaseError& error){rename_conflict=error.is("23505");}
    assert(rename_conflict);
    store.audit(admin,person,"rename","Reviewed spelling","requested",{{"value","Renamed"}});
    store.audit(admin,person,"rename","Reviewed spelling","applied",{{"value","Renamed"}});
    invalid([&]{store.audit(viewer,person,"rename","No authority","requested",{{"value","Forged"}});});
    answer=store.read(q,investigator);assert(answer.dump().find("Reviewed spelling")!=std::string::npos);
    assert(answer.at("can_read_addresses")==false && answer.dump().find("203.0.113.")==std::string::npos);
    {
        auto s=database.session();
        s.exec("update account.gm_permissions set deny=array['investigate.sessions'] where account_id=$1::uuid",{admin});
    }
    answer=store.read(q,admin);assert(answer.at("can_read_addresses")==false); // No stale address grant.
    {
        auto s=database.session();
        s.exec("update account.accounts set status='banned' where id=$1::uuid",{investigator});
    }
    invalid([&]{store.read(q,investigator);});
    // The only account history surface is a narrow, PUBLIC-revoked function.
    {
        auto s=database.session();
        assert(!s.exec("select exists(select 1 from pg_proc p,aclexplode(coalesce(p.proacl,acldefault('f',p.proowner))) a"
                      " where p.oid='account.gm_records_history(uuid,text,text,bigint,integer,boolean,text)'::regprocedure"
                      " and a.grantee=0 and a.privilege_type='EXECUTE')").boolean(0,0));
    }
}
