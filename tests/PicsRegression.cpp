#include "Utils/SteamMetadata/PicsRequest.h"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {
    void Require(bool condition, const char* message)
    {
        if (!condition) {
            std::cerr << "FAIL: " << message << '\n';
            std::exit(1);
        }
    }

    void Varint(std::string& out, uint64_t value)
    {
        while (value >= 0x80) {
            out.push_back(static_cast<char>((value & 0x7f) | 0x80));
            value >>= 7;
        }
        out.push_back(static_cast<char>(value));
    }

    void Integer(std::string& out, uint32_t field, uint64_t value)
    {
        Varint(out, field << 3);
        Varint(out, value);
    }

    void Bytes(std::string& out, uint32_t field, const std::string& value)
    {
        Varint(out, (field << 3) | 2);
        Varint(out, value.size());
        out += value;
    }
}

int main()
{
    // Independent wire fixture, not serialized with the schema being tested.
    // SteamDatabase/Protobufs: steammessages_clientserver_appinfo.proto.
    std::string app;
    Integer(app, 1, 548430);
    Integer(app, 2, 42128721);
    Bytes(app, 4, std::string(20, '\x12'));
    Bytes(app, 5, "appinfo body");
    Integer(app, 6, 1);
    Integer(app, 7, 1024);
    std::string package;
    Integer(package, 1, 99);
    Integer(package, 2, 17);
    Bytes(package, 4, std::string(20, '\x34'));
    Bytes(package, 5, "package body");
    std::string fixture;
    Bytes(fixture, 1, app);
    Integer(fixture, 2, 548431);
    Bytes(fixture, 3, package);
    Integer(fixture, 4, 12345);
    Integer(fixture, 5, 0);
    Integer(fixture, 6, 1);
    Integer(fixture, 7, 4096);
    Bytes(fixture, 8, "appinfo.example");
    CMsgClientPICSProductInfoResponse response;
    Require(response.ParseFromString(fixture), "parse independent PICS fixture");
    Require(response.apps_size() == 1 && response.apps(0).appid() == 548430,
            "field 1 contains app records");
    Require(response.unknown_appids_size() == 1 && response.unknown_appids(0) == 548431,
            "field 2 contains unknown app IDs");
    Require(response.packages_size() == 1 && response.packages(0).packageid() == 99,
            "field 3 contains package records");
    Require(response.unknown_packageids_size() == 1 && response.unknown_packageids(0) == 12345,
            "field 4 contains unknown package IDs");
    Require(response.apps(0).change_number() == 42128721 && response.apps(0).sha().size() == 20 &&
            response.apps(0).buffer() == "appinfo body" && response.apps(0).size() == 1024,
            "app metadata field meanings");
    Require(!response.meta_data_only() && response.response_pending() &&
            response.http_min_size() == 4096 && response.http_host() == "appinfo.example",
            "metadata/pending/HTTP field meanings");
    CMsgClientPICSProductInfoResponse truncated;
    Require(!truncated.ParseFromString(fixture.substr(0, fixture.size() - 1)),
            "reject truncated wire response");

    CMsgClientPICSProductInfoRequest request;
    request.add_apps()->set_appid(431960);
    auto* existing = request.add_apps();
    existing->set_appid(548430);
    existing->set_access_token(77);
    request.add_packages()->set_packageid(99);
    request.set_sequence_number(42);
    request.set_single_response(true);
    request.set_meta_data_only(true);
    const std::vector<PicsRequest::ConfiguredApp> configured = {
        {548430, 88}, {548431, 0}, {548431, 0}, {802641, 123}, {0, 0}};
    Require(PicsRequest::Amend(request, configured), "amend bounded native request");
    Require(request.apps_size() == 4 && request.apps(0).appid() == 431960 &&
            request.apps(1).access_token() == 77 && request.apps(2).appid() == 548431 &&
            request.apps(3).access_token() == 123,
            "retain original apps/tokens and deduplicate additions");
    Require(!request.meta_data_only() && request.sequence_number() == 42 &&
            request.single_response() && request.packages_size() == 1 &&
            request.packages(0).packageid() == 99,
            "retain native sequence/packages/options while requesting full data");
    Require(!PicsRequest::Amend(request, configured), "repeated amendment is idempotent");

    auto before = request.SerializeAsString();
    Require(!PicsRequest::Amend(request, {} ) && request.SerializeAsString() == before,
            "empty configuration leaves request unchanged");
    CMsgClientPICSProductInfoRequest large;
    large.set_meta_data_only(true);
    for (int i = 0; i < 1096; ++i) large.add_apps()->set_appid(i + 1);
    before = large.SerializeAsString();
    Require(!PicsRequest::Amend(large, configured) && large.SerializeAsString() == before,
            "large metadata refresh remains byte-for-byte unchanged");
    CMsgClientPICSProductInfoRequest boundary;
    boundary.set_meta_data_only(true);
    for (int i = 0; i < 63; ++i) boundary.add_apps()->set_appid(i + 1);
    before = boundary.SerializeAsString();
    Require(!PicsRequest::Amend(boundary, configured) && boundary.SerializeAsString() == before,
            "capacity failure never leaves a partially modified request");

    std::cout << "PASS: PICS response wire tags, unknown IDs, pending/HTTP metadata, "
                 "truncation, native request preservation, deduplication, tokens, "
                 "idempotence, large batches and atomic capacity check\n";
}
