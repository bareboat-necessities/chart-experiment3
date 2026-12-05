#include "enc_signals.hpp"

#include <ogr_feature.h>

#include <array>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

void defineFields(OGRFeatureDefn& definition,
                  std::initializer_list<std::pair<const char*, OGRFieldType>> types) {
    // Features retain a reference to the test definition while they are alive.
    definition.Reference();
    for (const auto& [name, type] : types) {
        const OGRFieldDefn field(name, type);
        definition.AddFieldDefn(&field);
    }
}

void requireEqual(std::string_view expected, std::string_view actual) {
    if (expected != actual) {
        throw std::runtime_error("expected " + std::string(expected) + ", got " + std::string(actual));
    }
}

void lights() {
    OGRFeatureDefn definition("LIGHTS");
    defineFields(definition, {{"LITCHR", OFTInteger}, {"COLOUR", OFTStringList},
                              {"SIGGRP", OFTString}, {"SIGPER", OFTReal}, {"HEIGHT", OFTReal}, {"VALNMR", OFTReal},
                              {"CATLIT", OFTStringList}, {"STATUS", OFTIntegerList}});
    OGRFeature light(&definition);
    const char* green[]{"4", nullptr};
    const char* whiteRed[]{"1", "3", nullptr};

    requireEqual("", chart::encLightCode(light));
    light.SetField("LITCHR", 2);
    light.SetField("COLOUR", green);
    light.SetField("SIGGRP", "(1)");
    light.SetField("SIGPER", 2.5);
    requireEqual("Fl(1)G 2.5s", chart::encLightCode(light));

    light.SetField("LITCHR", 25);
    light.SetField("COLOUR", whiteRed);
    light.SetField("SIGGRP", "(6)(1)");
    light.SetField("SIGPER", 15.0);
    requireEqual("Q(6)+LFl(1)WR 15s", chart::encLightCode(light));

    light.SetField("LITCHR", 13);
    light.SetField("SIGGRP", "()(2+3)");
    requireEqual("FFl(2+3)WR 15s", chart::encLightCode(light));

    light.SetField("LITCHR", 14);
    light.SetField("SIGGRP", "(2)(1)");
    requireEqual("Fl(2)+LFl(1)WR 15s", chart::encLightCode(light));

    light.SetField("LITCHR", 16);
    light.SetField("SIGGRP", "()(3)");
    requireEqual("FLFl(3)WR 15s", chart::encLightCode(light));

    light.SetField("LITCHR", 12);
    light.SetField("SIGGRP", "(AA)");
    light.SetField("SIGPER", 6.25);
    light.SetField("HEIGHT", 12.5);
    light.SetField("VALNMR", 7.0);
    int occasional[]{2};
    light.SetField(light.GetFieldIndex("STATUS"), 1, occasional);
    requireEqual("Mo(AA)WR 6.25s 12.5m 7M (occas)", chart::encLightCode(light));

    light.SetField("COLOUR", green);
    light.SetField("LITCHR", 1);
    light.SetField("SIGGRP", "(1)");
    light.SetFieldNull(light.GetFieldIndex("SIGPER"));
    light.SetFieldNull(light.GetFieldIndex("VALNMR"));
    light.SetFieldNull(light.GetFieldIndex("STATUS"));
    light.SetField("HEIGHT", 0.0);
    requireEqual("F G 0m", chart::encLightCode(light));
    light.SetField("HEIGHT", -3.0);
    requireEqual("F G", chart::encLightCode(light));

    const char* invalidColors[]{"0", "15", "4grey", nullptr};
    light.SetField("LITCHR", 42);
    light.SetField("COLOUR", invalidColors);
    light.SetField("SIGGRP", "(2)(!");
    light.SetField("SIGPER", std::numeric_limits<double>::infinity());
    requireEqual("", chart::encLightCode(light));
}

void fogSignals() {
    OGRFeatureDefn definition("FOGSIG");
    defineFields(definition, {{"CATFOG", OFTInteger}, {"SIGGRP", OFTString},
                              {"SIGPER", OFTReal}, {"SIGGEN", OFTInteger}});
    OGRFeature fog(&definition);
    requireEqual("", chart::encFogSignalCode(fog));

    fog.SetField("CATFOG", 9);
    fog.SetField("SIGGEN", 2);
    requireEqual("Gong", chart::encFogSignalCode(fog));

    fog.SetField("CATFOG", 10);
    fog.SetField("SIGGEN", 1);
    fog.SetField("SIGGRP", "1");
    fog.SetField("SIGPER", 13.0);
    requireEqual("Horn(1) 13s", chart::encFogSignalCode(fog));

    fog.SetField("CATFOG", 3);
    fog.SetField("SIGGRP", "(N)");
    fog.SetField("SIGPER", 60.0);
    requireEqual("Siren Mo(N) 60s", chart::encFogSignalCode(fog));

    fog.SetField("CATFOG", 51);
    fog.SetField("SIGGEN", 3);
    fog.SetFieldNull(fog.GetFieldIndex("SIGGRP"));
    fog.SetFieldNull(fog.GetFieldIndex("SIGPER"));
    requireEqual("Fog Sig (man)", chart::encFogSignalCode(fog));
}

void serializedFogSignals() {
    using Field = std::pair<std::string, std::string>;
    requireEqual("", chart::encFogSignalCode(std::span<const Field>{}));
    const std::array<Field, 4> fog{{
        {"CATFOG", " 10 "}, {"SIGGRP", " (2) "}, {"SIGPER", " 20.0 "}, {"SIGGEN", "(1:3)"}
    }};
    requireEqual("Horn(2) 20s (man)", chart::encFogSignalCode(fog));
    const std::array<Field, 3> morse{{{"CATFOG", "3"}, {"SIGGRP", " (N) "}, {"SIGPER", "60"}}};
    requireEqual("Siren Mo(N) 60s", chart::encFogSignalCode(morse));
    const std::array<Field, 4> invalid{{
        {"CATFOG", "42"}, {"SIGGRP", "(2+)"},
        {"SIGPER", "Infinity"}, {"SIGGEN", "3bad"}
    }};
    requireEqual("", chart::encFogSignalCode(invalid));
}

} // namespace

int main() {
    try {
        lights();
        fogSignals();
        serializedFogSignals();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
