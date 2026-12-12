/*
   Copyright (C) 2002, 2003, 2004, 2005, 2006, 2007, 2008, 2009, 2010,
   2011, 2012 Her Majesty the Queen in Right of Canada (Communications
   Research Center Canada)

   Copyright (C) 2025
   Matthias P. Braendli, matthias.braendli@mpb.li
   */
/*
   This file is part of ODR-DabMux.

   ODR-DabMux is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as
   published by the Free Software Foundation, either version 3 of the
   License, or (at your option) any later version.

   ODR-DabMux is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with ODR-DabMux.  If not, see <http://www.gnu.org/licenses/>.
*/

#include <cmath>
#include <set>
#include <algorithm>
#include <memory>
#include <boost/property_tree/info_parser.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/split.hpp>

#include "DabMultiplexer.h"
#include "ConfigParser.h"
#include "ManagementServer.h"
#include "crc.h"
#include "utils.h"
#include "Eti.h"

using namespace std;

uint64_t MuxTime::init(uint32_t tist_at_fct0_ms, double tist_offset)
{
    // Things we must guarantee, up to granularity of 24ms:
    // Difference between current time and EDI time = tist_offset
    // TIST of frame 0 = tist_at_fct0_ms
    // In order to achieve the second, we calculate the initial
    // counter value so that FCT0 corresponds to the desired TIST.
    //
    // Changing the tist_offset at runtime will throw off the TIST@FCT0 value
    m_tist_offset_ms = std::lround(tist_offset * 1000);

    using Sec = chrono::seconds;
    const auto now = chrono::system_clock::now() +
        chrono::milliseconds(std::lround(tist_offset * 1000.0));

    const auto offset = now - chrono::time_point_cast<Sec>(now);
    if (offset >= chrono::seconds(1)) {
        throw std::logic_error("Invalid startup offset calculation for TIST! " +
                to_string(chrono::duration_cast<chrono::milliseconds>(offset).count()) +
                " ms");
    }
    const time_t t_now = chrono::system_clock::to_time_t(chrono::time_point_cast<Sec>(now));
    const auto offset_ms = chrono::duration_cast<chrono::milliseconds>(offset).count();

    m_edi_time = t_now;
    m_pps_offset_ms = std::lround(offset_ms / 24.0) * 24;

    const auto counter_offset = tist_at_fct0_ms / 24;
    const auto offset_as_count = m_pps_offset_ms / 24;

    return (250 - counter_offset + offset_as_count) % 250;
}

constexpr int TIMESTAMP_LEVEL_2_SHIFT = 14;

void MuxTime::increment_timestamp()
{
    m_pps_offset_ms += 24;
    if (m_pps_offset_ms >= 1000) {
        m_pps_offset_ms -= 1000;
        m_edi_time += 1;

        // Also update MNSC time for next time FP==0
        mnsc_increment_time = true;
    }
}

void MuxTime::set_tist_offset(double new_tist_offset)
{
    const int32_t new_tist_offset_ms = std::lround(new_tist_offset * 1000.0);
    int32_t delta = m_tist_offset_ms - new_tist_offset_ms;
    if (delta > 0) {
        while (delta > 0) {
            increment_timestamp();
            delta -= 24;
        }
    }
    else if (delta < 0) {
        while (delta < 0) {
            m_edi_time -= 1;
            delta += 1000;
        }
        // compensate the we subtracted too much
        while (delta > 0) {
            increment_timestamp();
            delta -= 24;
        }
    }
    m_tist_offset_ms = new_tist_offset_ms;
}

std::pair<uint32_t, std::time_t> MuxTime::get_tist_seconds()
{
    auto timestamp = m_pps_offset_ms * 16384;
    return {timestamp % 0xfa0000, m_edi_time};
}

std::pair<uint32_t, std::time_t> MuxTime::get_milliseconds_seconds()
{
    auto tist_seconds = get_tist_seconds();
    return {tist_seconds.first >> TIMESTAMP_LEVEL_2_SHIFT, tist_seconds.second};
}


void DabMultiplexerConfig::read(const std::string& filename)
{
    m_config_file = "";
    try {
        if (stringEndsWith(filename, ".json")) {
            read_json(filename, pt);
        }
        else {
            read_info(filename, pt);
        }
        m_config_file = filename;
    }
    catch (const boost::property_tree::file_parser_error& e)
    {
        etiLog.level(warn) << "Failed to read " << filename;
    }
}

DabMultiplexer::DabMultiplexer(DabMultiplexerConfig& config, ClockTAI& clock_tai) :
    RemoteControllable("mux"),
    m_config(config),
    m_time(),
    ensemble(std::make_shared<dabEnsemble>()),
    m_clock_tai(clock_tai)
{
    RC_ADD_PARAMETER(frames, "Show number of frames generated [read-only]");
    RC_ADD_PARAMETER(tist_offset, "Configured tist-offset");
    RC_ADD_PARAMETER(reload_linking, "Write 1 to this parameter to trigger a reload of the linkage sets, frequency info and other-services from the config [write-only]");
    RC_ADD_PARAMETER(fic_repetition_correction, "In highly loaded ensembles, nominal repetition rates cannot be respected. Increase this correction factor to allow longer deadlines.");
    RC_ADD_PARAMETER(reconfig_stage, "Stage a sub-channel change: <subchannel>:<bitrate>:<EEP_A|EEP_B>:<1-4> or <subchannel>:<bitrate>:UEP:<1-5>. Get lists the staged changes [experimental]");
    RC_ADD_PARAMETER(reconfig_clear, "Write 1 to drop the staged changes [write-only, experimental]");
    RC_ADD_PARAMETER(reconfig_apply, "Apply the staged changes: 'splice' (next 20-CIF boundary, no signalling) or 'announce[:<lead CIFs 1-230>[:<FIG 0/0 change flags 1-3>]]' [write-only, experimental]");
    RC_ADD_PARAMETER(reconfig_state, "State of the dynamic reconfiguration [read-only, experimental]");
}

void DabMultiplexer::set_edi_config(const edi::configuration_t& new_edi_conf)
{
    edi_conf = new_edi_conf;
    edi_sender = make_shared<edi::Sender>(edi_conf);
}


// Run a set of checks on the configuration
void DabMultiplexer::prepare(bool require_tai_clock)
{
    parse_ptree(m_config.pt, ensemble);

    /* Create the appropriate FIG carousel based on config.
     * This must happen after parse_ptree() which sets ensemble->fic_scheduler
     */
    m_scheduler_type = ensemble->fic_scheduler;
    auto time_func = [&]() { return m_time.get_milliseconds_seconds(); };

    switch (m_scheduler_type) {
        case FIC::FIGSchedulerType::Classic:
            {
                etiLog.level(info) << "Using classic FIG scheduler";
                m_fig_carousel_classic.emplace(ensemble, time_func, false);
                break;
            }
        case FIC::FIGSchedulerType::ClassicRateTuning:
            {
                etiLog.level(info) << "Using classic FIG scheduler with per-FIG rate tuning";
                m_fig_carousel_classic.emplace(ensemble, time_func, true);
                break;
            }
        case FIC::FIGSchedulerType::Priority:
            {
                etiLog.level(info) << "Using priority-based FIG scheduler";
                m_fig_carousel_priority.emplace(ensemble, time_func);
                break;
            }
    }

    rcs.enrol(this);
    rcs.enrol(ensemble.get());

    prepare_subchannels();
    prepare_services_components();
    prepare_data_inputs();
    if (not ensemble->validate_linkage_sets()) {
        etiLog.log(error, "Linkage set definition error");
        throw MuxInitException();
    }

    if (ensemble->subchannels.size() == 0) {
        etiLog.log(error, "can't multiplex no subchannel!");
        throw MuxInitException();
    }

    // Dropped services and components (experimental): check the config,
    // apply it, and accept drop requests from the remote control.
    for (const auto& srv : ensemble->services) {
        if (not srv->dropped) {
            continue;
        }
        for (const auto& comp : ensemble->components) {
            if (comp->serviceId == srv->id and comp->SCIdS != 0 and
                    not comp->dropped) {
                etiLog.level(error) << "Service " << srv->uid <<
                    " is dropped but its secondary component " << comp->uid <<
                    " is not: drop the component as well";
                throw MuxInitException();
            }
        }
    }
    for (auto& srv : ensemble->services) {
        srv->hidden = srv->hidden_request or srv->dropped;
        DabService *p = srv.get();
        srv->drop_handler = [this, p](bool drop) { request_service_drop(*p, drop); };
    }
    for (auto& comp : ensemble->components) {
        comp->hidden = comp->hidden_request or comp->dropped;
        DabComponent *p = comp.get();
        comp->drop_handler = [this, p](bool drop) { request_component_drop(*p, drop); };
    }

    unsigned configured_cu = 0;
    size_t num_dropped = 0;
    for (auto& sub : ensemble->subchannels) {
        sub->dropped = subchannel_dropped(*sub, false);
        configured_cu += sub->getSizeCu();
        if (sub->dropped) {
            num_dropped++;
        }
    }
    const uint16_t used_cu = repack_subchannels();

    if (used_cu > 864) {
        etiLog.log(error, "Total size in CU exceeds 864");
        printSubchannels(ensemble->subchannels);
        throw MuxInitException();
    }
    if (num_dropped > 0 or configured_cu > 864) {
        etiLog.level(info) << "Sub-channels: " << used_cu << " CU used, " <<
            num_dropped << " of " << ensemble->subchannels.size() <<
            " dropped, " << configured_cu << " CU if none were dropped";
    }

    const uint32_t tist_at_fct0_ms = m_config.pt.get<double>("general.tist_at_fct0", 0);
    currentFrame = m_time.init(tist_at_fct0_ms, m_config.pt.get<double>("general.tist_offset", 0.0));
    m_time.mnsc_increment_time = false;

    bool tist_enabled = m_config.pt.get("general.tist", false);

    auto tist_edi_time = m_time.get_tist_seconds();
    const auto timestamp = tist_edi_time.first;
    const auto edi_time = tist_edi_time.second;
    m_time.mnsc_time = edi_time;

    etiLog.log(info, "Startup CIF Count %i with timestamp: %d + %f",
            currentFrame, edi_time,
            (timestamp & 0xFFFFFF) / 16384000.0);

    // Try to load offset once

    m_tai_clock_required = (tist_enabled and edi_conf.enabled()) or require_tai_clock;

    if (m_tai_clock_required) {
        try {
            m_clock_tai.get_offset();
        }
        catch (const std::runtime_error& e) {
            etiLog.level(error) <<
                "Could not initialise TAI clock properly. "
                "TAI clock is required when TIST is enabled with an EDI output, "
                "or when a ZMQ output with metadata is used. "
                "Error: " << e.what();
            throw;
        }
    }

    if (ensemble->reconfig_counter == dabEnsemble::RECONFIG_COUNTER_HASH) {
        vector<uint32_t> data_to_hash;
        data_to_hash.push_back(ensemble->id);
        data_to_hash.push_back(ensemble->ecc);

        for (const auto& srv : ensemble->services) {
            data_to_hash.push_back(srv->id);
            data_to_hash.push_back(srv->ecc);
        }

        for (const auto& sc : ensemble->components) {
            data_to_hash.push_back(sc->serviceId);
            data_to_hash.push_back(sc->subchId);
            data_to_hash.push_back(sc->type);
            data_to_hash.push_back(sc->SCIdS);
        }


        for (const auto& sub : ensemble->subchannels) {
            data_to_hash.push_back(sub->id);
            data_to_hash.push_back(sub->startAddress);
            data_to_hash.push_back(sub->bitrate);

            uint32_t t = 0;
            switch (sub->type) {
                case subchannel_type_t::DABAudio : t = 1; break;
                case subchannel_type_t::DABPlusAudio: t = 2; break;
                case subchannel_type_t::DataDmb: t = 3; break;
                case subchannel_type_t::Packet: t= 4; break;
            }
            data_to_hash.push_back(t);
            data_to_hash.push_back(sub->protection.to_tpl());
        }

        uint16_t crc_tmp = 0xFFFF;
        crc_tmp = crc16(crc_tmp,
                reinterpret_cast<uint16_t*>(data_to_hash.data()),
                data_to_hash.size() * sizeof(data_to_hash.data()) / sizeof(uint16_t));

        ensemble->reconfig_counter = crc_tmp % 1024;
        etiLog.level(info) << "Calculated FIG 0/7 Count = " << ensemble->reconfig_counter;
    }

    if (m_fig_carousel_classic)
        m_fig_carousel_classic->set_rate_correction(m_config.pt.get<double>("general.fic-repetition-correction", 1.0));
}


// Check and adjust subchannels
void DabMultiplexer::prepare_subchannels()
{
    set<unsigned char> ids;

    for (auto subchannel : ensemble->subchannels) {
        if (ids.find(subchannel->id) != ids.end()) {
            etiLog.log(error,
                    "Subchannel %u is set more than once!",
                    subchannel->id);
            throw MuxInitException();
        }
        ids.insert(subchannel->id);
    }
}

// Check and adjust services and components
void DabMultiplexer::prepare_services_components()
{
    set<uint32_t> ids;
    dabProtection* protection = nullptr;

    vec_sp_component::iterator component;
    vec_sp_subchannel::iterator subchannel;

    for (auto service : ensemble->services) {
        if (ids.find(service->id) != ids.end()) {
            etiLog.log(error,
                    "Service id 0x%x (%u) is set more than once!",
                    service->id, service->id);
            throw MuxInitException();
        }

        // Get first component of this service
        component = getComponent(ensemble->components, service->id);
        if (component == ensemble->components.end()) {
            etiLog.log(error,
                    "Service id 0x%x (%u) includes no component!",
                    service->id, service->id);
            throw MuxInitException();
        }

        rcs.enrol(service.get());

        // Adjust components type for DAB+
        while (component != ensemble->components.end()) {
            subchannel =
                getSubchannel(ensemble->subchannels, (*component)->subchId);
            if (subchannel == ensemble->subchannels.end()) {
                etiLog.log(error, "Error, service %u component "
                        "links to the invalid subchannel %u",
                        (*component)->serviceId, (*component)->subchId);
                throw MuxInitException();
            }

            protection = &(*subchannel)->protection;
            switch ((*subchannel)->type) {
                case subchannel_type_t::DABPlusAudio:
                    {
                        if (protection->form == EEP) {
                            /* According to ETSI TS 102 563 Clause 7.1 FIC signalling:
                             *
                             * "AAC audio services are signalled in the same way
                             * as Layer II audio services with the exception
                             * that the ASCTy carried in FIG 0/2 (see EN 300
                             * 401, clause 6.3.1) is set to the value
                             * 1 1 1 1 1 1."
                             */
                            (*component)->type = 0x3f;
                        }
                    }
                    break;
                case subchannel_type_t::DABAudio:
                    {
                        if (protection->form == EEP) {
                            /* ASCTy change to 0x0, because DAB mp2 is using
                             */
                            (*component)->type = 0x0;
                        }
                    }
                    break;
                case subchannel_type_t::DataDmb:
                case subchannel_type_t::Packet:
                    break;
                default:
                    etiLog.log(error,
                            "Error, unknown subchannel type");
                    throw MuxInitException();
            }
            component = getComponent(ensemble->components,
                    service->id, component);
        }
    }

    // Init packet components SCId
    int cur_packetid = 0;
    for (auto component : ensemble->components) {
        subchannel = getSubchannel(ensemble->subchannels,
                component->subchId);
        if (subchannel == ensemble->subchannels.end()) {
            etiLog.log(error,
                    "Subchannel %i does not exist for component "
                    "of service %i",
                    component->subchId, component->serviceId);
            throw MuxInitException();
        }

        if ((*subchannel)->type == subchannel_type_t::Packet) {
            component->packet.id = cur_packetid++;
        }

        rcs.enrol(component.get());
    }
}

void DabMultiplexer::prepare_data_inputs()
{
    dabProtection* protection = nullptr;

    // Prepare and check the data inputs
    for (auto subchannel = ensemble->subchannels.begin();
            subchannel != ensemble->subchannels.end();
            ++subchannel) {
        protection = &(*subchannel)->protection;

        // Start addresses are set by repack_subchannels() in prepare(),
        // once the dropped sub-channels are known.

        (*subchannel)->input->open((*subchannel)->inputUri);

        // TODO Check errors
        int subch_bitrate = (*subchannel)->input->setBitrate( (*subchannel)->bitrate);
        if (subch_bitrate <= 0) {
            etiLog.level(error) << "can't set bitrate for source " <<
                (*subchannel)->inputUri;
            throw MuxInitException();
        }
        (*subchannel)->bitrate = subch_bitrate;

        /* Use EEP unless we find a UEP configuration
         * UEP is only used for MPEG audio, but some bitrates don't
         * have a UEP profile (EN 300 401 Clause 6.2.1).
         * For these bitrates, we must switch to EEP.
         *
         * AAC audio and data is already EEP
         */
        if (protection->form == UEP) {
            protection->form = EEP;
            for (int i = 0; i < 64; i++) {
                if ( (*subchannel)->bitrate == BitRateTable[i] &&
                        protection->level == ProtectionLevelTable[i] ) {
                    protection->form = UEP;
                    protection->uep.tableIndex = i;
                }
            }
        }

        /* EEP B can only be used for subchannels with bitrates
         * multiple of 32kbit/s
         */
        if ( protection->form == EEP &&
             protection->eep.profile == EEP_B &&
             subch_bitrate % 32 != 0 ) {
            etiLog.level(error) <<
                "Cannot use EEP_B protection for subchannel " <<
                (*subchannel)->inputUri <<
                ": bitrate not multiple of 32kbit/s";
            throw MuxInitException();
        }
    }
}

void DabMultiplexer::reload_linking()
{
    try {
        DabMultiplexerConfig new_conf;
        new_conf.read(m_config.config_file());
        if (new_conf.valid()) {

            bool linkage_sets_valid = false;
            std::vector<std::shared_ptr<LinkageSet> > linkagesets;

            try {
                const auto pt_linking = new_conf.pt.get_child_optional("linking");
                parse_linkage(pt_linking, linkagesets);

                etiLog.level(info) << "Validating " << linkagesets.size() << " new linkage sets.";

                linkage_sets_valid = ensemble->validate_linkage_sets(
                        ensemble->services, linkagesets);
                if (not linkage_sets_valid) {
                    etiLog.level(warn) << "New linkage set validation failed";
                }
            }
            catch (const std::runtime_error& e)
            {
                etiLog.level(warn) << "Failed to validate new linkage sets: " << e.what();
            }


            bool freq_info_valid = false;
            std::vector<FrequencyInformation> frequency_information;

            try {
                const auto pt_frequency_information = new_conf.pt.get_child_optional(
                        "frequency_information");
                parse_freq_info(pt_frequency_information, frequency_information);
                freq_info_valid = true;
            }
            catch (const std::runtime_error& e)
            {
                etiLog.level(warn) << "Failed to validate new frequency info: " << e.what();
            }

            bool services_oe_valid = false;
            std::vector<ServiceOtherEnsembleInfo> services_other_ensemble;

            try {
                const auto pt_other_services = new_conf.pt.get_child_optional("other-services");
                parse_other_service_linking(pt_other_services, services_other_ensemble);
                services_oe_valid = true;
            }
            catch (const std::runtime_error& e)
            {
                etiLog.level(warn) << "Failed to validate new services in other onsembles: " << e.what();
            }

            if (linkage_sets_valid and freq_info_valid and services_oe_valid) {
                ensemble->set_linking_config(linkagesets, frequency_information, services_other_ensemble);
                etiLog.level(info) << "Loaded new linkage sets and frequency info.";
            }
        }
    }
    catch (const std::exception& e)
    {
        etiLog.level(warn) << "Failed to update linkage sets: " << e.what();
    }
}

/* Helper method for FIG carousel write_fibs - abstracts the scheduler type */
size_t DabMultiplexer::fig_carousel_write_fibs(uint8_t* buf, uint64_t current_frame, bool fib3_present)
{
    if (m_fig_carousel_priority) {
        return m_fig_carousel_priority->write_fibs(buf, current_frame, fib3_present);
    } else if (m_fig_carousel_classic) {
        return m_fig_carousel_classic->write_fibs(buf, current_frame, fib3_present);
    }
    return 0;
}

/*  Each call creates one ETI frame */
void DabMultiplexer::mux_frame(std::vector<std::shared_ptr<DabOutput> >& outputs)
{
    unsigned char etiFrame[6144];
    unsigned short index = 0;

    // FIC Length, DAB Mode I, II, IV -> FICL = 24, DAB Mode III -> FICL = 32
    unsigned FICL =
        (ensemble->transmission_mode == TransmissionMode_e::TM_III ? 32 : 24);

    // For EDI, save ETI(LI) Management data into a TAG Item DETI
    edi::TagDETI edi_tagDETI;
    edi::TagStarPTR edi_tagStarPtr("DETI");
    vector<edi::TagESTn> edi_est_tags;

    // The above Tag Items will be assembled into a TAG Packet
    edi::TagPacket edi_tagpacket(edi_conf.tagpacket_alignment);

    const bool tist_enabled = m_config.pt.get("general.tist", false);

    int tai_utc_offset = 0;
    if (tist_enabled and m_tai_clock_required) {
        try {
            tai_utc_offset = m_clock_tai.get_offset();
        }
        catch (const std::runtime_error& e) {
            etiLog.level(error) << "Could not get UTC-TAI offset for EDI timestamp";
        }
    }

    auto tist_edi_time = m_time.get_tist_seconds();
    const auto timestamp = tist_edi_time.first;
    const auto edi_time = tist_edi_time.second;
    /*
    etiLog.level(debug) << "Frame " << currentFrame << " " << edi_time <<
        " + " << (timestamp >> TIMESTAMP_LEVEL_2_SHIFT);
        */

    // Schedule or apply a dynamic reconfiguration before anything in this
    // frame (STC, FIC, MST) reads the sub-channel organisation.
    process_reconfig();

    // The sub-channels in this frame: all but the dropped ones (experimental)
    vec_sp_subchannel subchannels;
    subchannels.reserve(ensemble->subchannels.size());
    for (const auto& sub : ensemble->subchannels) {
        if (not sub->dropped) {
            subchannels.push_back(sub);
        }
    }

    // Initialise the ETI frame
    memset(etiFrame, 0, 6144);

    /**********************************************************************
     **********   Section SYNC of ETI(NI, G703)   *************************
     **********************************************************************/

    // See ETS 300 799 Clause 6
    eti_SYNC *etiSync = (eti_SYNC *) etiFrame;

    etiSync->ERR = edi_tagDETI.stat = 0xFF; // ETS 300 799, 5.2, no error

    //****** Field FSYNC *****//
    // See ETS 300 799, 6.2.1.2
    if ((currentFrame & 1) == 0) {
        etiSync->FSYNC = ETI_FSYNC1;
    }
    else {
        etiSync->FSYNC = ETI_FSYNC1 ^ 0xffffff;
    }

    /**********************************************************************
     ***********   Section LIDATA of ETI(NI, G703)   **********************
     **********************************************************************/

    // See ETS 300 799 Figure 5 for a better overview of these fields.

    //****** Section FC ***************************************************/
    // 4 octets, starts at offset 4
    eti_FC *fc = (eti_FC *) &etiFrame[4];

    //****** FCT ******//
    fc->FCT = currentFrame % 250;
    edi_tagDETI.dlfc = currentFrame % 5000;

    //****** FICF ******//
    // Fast Information Channel Flag, 1 bit, =1 if FIC present
    fc->FICF = edi_tagDETI.ficf = 1;

    //****** NST ******//
    /* Number of audio of data sub-channels, 7 bits, 0-64.
     * In the 15-frame period immediately preceding a multiplex
     * re-configuration, NST can take the value 0 (see annex E).
     */
    fc->NST = subchannels.size();

    //****** FP ******//
    /* Frame Phase, 3 bit counter, tells the COFDM generator
     * when to insert the TII. Is also used by the MNSC.
     */
    fc->FP = edi_tagDETI.fp = currentFrame & 0x7;

    //****** MID ******//
    //Mode Identity, 2 bits, 01 ModeI, 10 modeII, 11 ModeIII, 00 ModeIV
    switch (ensemble->transmission_mode) {
        case TransmissionMode_e::TM_I:
            fc->MID = edi_tagDETI.mid = 1;
            break;
        case TransmissionMode_e::TM_II:
            fc->MID = edi_tagDETI.mid = 2;
            break;
        case TransmissionMode_e::TM_III:
            fc->MID = edi_tagDETI.mid = 3;
            break;
        case TransmissionMode_e::TM_IV:
            fc->MID = edi_tagDETI.mid = 0;
            break;
    }

    //****** FL ******//
    /* Frame Length, 11 bits, nb of words(4 bytes) in STC, EOH and MST
     * if NST=0, FL=1+FICL words, FICL=24 or 32 depending on the mode.
     * The FL is given in words (4 octets), see ETS 300 799 5.3.6 for details
     */

    uint16_t subchannel_sizes = 0;
    for (const auto& subchannel : subchannels)
        subchannel_sizes += subchannel->getSizeWord();

    const uint16_t FLtmp = 1 + FICL + (fc->NST) + subchannel_sizes;

    fc->setFrameLength(FLtmp);
    index = 8;

    /******* Section STC **************************************************/
    // Stream Characterization,
    //  number of channels * 4 octets = nb octets total
    int edi_stream_id = 1;
    for (auto subchannel : subchannels) {
        eti_STC *sstc = (eti_STC *) & etiFrame[index];

        sstc->SCID = subchannel->id;
        sstc->startAddress_high = subchannel->startAddress / 256;
        sstc->startAddress_low = subchannel->startAddress % 256;
        sstc->TPL = subchannel->protection.to_tpl();

        // Sub-channel Stream Length, multiple of 64 bits
        sstc->STL_high = subchannel->getSizeDWord() / 256;
        sstc->STL_low = subchannel->getSizeDWord() % 256;

        edi::TagESTn tag_ESTn;
        tag_ESTn.id = edi_stream_id++;
        tag_ESTn.scid = subchannel->id;
        tag_ESTn.sad = subchannel->startAddress;
        tag_ESTn.tpl = sstc->TPL;
        tag_ESTn.rfa = 0; // two bits
        tag_ESTn.mst_length = subchannel->getSizeByte() / 8;
        tag_ESTn.mst_data = nullptr;
        assert(subchannel->getSizeByte() % 8 == 0);

        edi_est_tags.push_back(std::move(tag_ESTn));
        index += 4;
    }

    /******* Section EOH **************************************************/
    // End of Header 4 octets
    eti_EOH *eoh = (eti_EOH *) & etiFrame[index];

    //MNSC Multiplex Network Signalling Channel, 2 octets

    eoh->MNSC = 0;

    struct tm time_tm;
    gmtime_r(&m_time.mnsc_time, &time_tm);

    switch (fc->FP & 0x3) {
        case 0:
            {
                eti_MNSC_TIME_0 *mnsc = (eti_MNSC_TIME_0 *) &eoh->MNSC;
                // Set fields according to ETS 300 799 -- 5.5.1 and A.2.2
                mnsc->type = 0;
                mnsc->identifier = 0;
                mnsc->rfa = 0;
            }

            if (m_time.mnsc_increment_time)
            {
                m_time.mnsc_increment_time = false;
                m_time.mnsc_time += 1;
            }
            break;
        case 1:
            {
                eti_MNSC_TIME_1 *mnsc = (eti_MNSC_TIME_1 *) &eoh->MNSC;
                mnsc->setFromTime(&time_tm);
                mnsc->accuracy = 1;
                mnsc->sync_to_frame = 1;
            }
            break;
        case 2:
            {
                eti_MNSC_TIME_2 *mnsc = (eti_MNSC_TIME_2 *) &eoh->MNSC;
                mnsc->setFromTime(&time_tm);
            }
            break;
        case 3:
            {
                eti_MNSC_TIME_3 *mnsc = (eti_MNSC_TIME_3 *) &eoh->MNSC;
                mnsc->setFromTime(&time_tm);
            }
            break;
    }

    edi_tagDETI.mnsc = eoh->MNSC;

    // CRC Cyclic Redundancy Checksum of the FC, STC and MNSC, 2 octets
    unsigned short nbBytesCRC = 4 + ((fc->NST) * 4) + 2;

    unsigned short CRCtmp = 0xFFFF;
    CRCtmp = crc16(CRCtmp, &etiFrame[4], nbBytesCRC);
    CRCtmp ^= 0xffff;
    eoh->CRC = htons(CRCtmp);

    /******* Section MST **************************************************/
    // Main Stream Data, if FICF=1 the first 96 or 128 bytes carry the FIC
    // (depending on mode)
    index = ((fc->NST) + 2 + 1) * 4;
    edi_tagDETI.fic_data = &etiFrame[index];
    edi_tagDETI.fic_length = FICL * 4;

    // Insert all FIBs using the selected scheduler
    const bool fib3_present = (ensemble->transmission_mode == TransmissionMode_e::TM_III);
    index += fig_carousel_write_fibs(&etiFrame[index], currentFrame, fib3_present);

    /**********************************************************************
     ******  Input Data Reading *******************************************
     **********************************************************************/

    for (size_t i = 0; i < subchannels.size(); i++) {
        auto& subchannel = subchannels[i];

        int sizeSubchannel = subchannel->getSizeByte();
        // no need to check enableTist because we always increment the timestamp
        int result = subchannel->readFrame(&etiFrame[index],
                        sizeSubchannel,
                        edi_time, tai_utc_offset, timestamp);

        if (result < 0) {
            etiLog.log(info,
                    "Subchannel %d read failed at ETI frame number: %d",
                    subchannel->id, currentFrame);
        }

        // save pointer to Audio or Data Stream into correct TagESTn for EDI
        edi_est_tags[i].mst_data = &etiFrame[index];

        index += sizeSubchannel;
    }

    // Dropped sub-channels: keep reading their inputs, as a disabled ZMQ
    // input is read today, and throw the data away. Their buffers then
    // behave as before when the sub-channel is restored.
    for (const auto& subchannel : ensemble->subchannels) {
        if (not subchannel->dropped) {
            continue;
        }
        const size_t size = subchannel->getSizeByte();
        if (m_dropped_scratch.size() < size) {
            m_dropped_scratch.resize(size);
        }
        subchannel->readFrame(m_dropped_scratch.data(), size,
                edi_time, tai_utc_offset, timestamp);
    }

    index = (3 + fc->NST + FICL) * 4;
    for (auto subchannel : subchannels) {
        index += subchannel->getSizeByte();
    }

    /******* Section EOF **************************************************/
    // End of Frame, 4 octets
    index = (FLtmp + 1 + 1) * 4;
    eti_EOF *eof = (eti_EOF *) & etiFrame[index];

    // CRC of Main Stream data (MST), 16 bits
    index = ((fc->NST) + 2 + 1) * 4;            // MST position

    unsigned short MSTsize = ((FLtmp) - 1 - (fc->NST)) * 4;    // data size

    CRCtmp = 0xffff;
    CRCtmp = crc16(CRCtmp, &etiFrame[index], MSTsize);
    CRCtmp ^= 0xffff;
    eof->CRC = htons(CRCtmp);

    //RFU, Reserved for future use, 2 bytes, should be 0xFFFF
    eof->RFU = htons(0xFFFF);

    /******* Section TIST *************************************************/
    // TimeStamps, 24 bits + 1 octet
    index = (FLtmp + 2 + 1) * 4;
    eti_TIST *tist = (eti_TIST *) & etiFrame[index];

    bool enableTist = m_config.pt.get("general.tist", false);
    if (enableTist) {
        tist->TIST = htonl(timestamp) | 0xff;
        edi_tagDETI.tsta = timestamp & 0xffffff;
    }
    else {
        tist->TIST = htonl(0xffffff) | 0xff;
        edi_tagDETI.tsta = 0xffffff;
    }

    if (tist_enabled and m_tai_clock_required) {
        edi_tagDETI.set_edi_time(edi_time, tai_utc_offset);
        edi_tagDETI.atstf = true;

        for (auto output : outputs) {
            shared_ptr<OutputMetadata> md_utco =
                make_shared<OutputMetadataUTCO>(edi_tagDETI.utco);
            output->setMetadata(md_utco);

            shared_ptr<OutputMetadata> md_edi_time =
                make_shared<OutputMetadataEDITime>(edi_tagDETI.seconds);
            output->setMetadata(md_edi_time);

            shared_ptr<OutputMetadata> md_dlfc =
                make_shared<OutputMetadataDLFC>(currentFrame % 5000);
            output->setMetadata(md_dlfc);
        }
    }

    /* Coding of the TIST, according to ETS 300 799 Annex C

    Bit number      b0(MSb)..b6     b7..b9   b10..b17   b18..b20   b21..b23(LSb)
    Bit number      b23(MSb)..b17   b16..b14 b13..b6    b5..b3     b2..b0(LSb)
    as uint32_t
    Width           7               3        8          3          3
    Timestamp level 1               2        3          4          5
    Valid range     [0..124], 127   [0..7]   [0..255]   [0..7]     [0..7]
    Approximate     8 ms            1 ms     3,91 us    488 ns     61 ns
    time resolution
    */
    m_time.increment_timestamp();

    /**********************************************************************
     ***********   Section FRPD   *****************************************
     **********************************************************************/

    int frame_size = (FLtmp + 1 + 1 + 1 + 1) * 4;

    for (auto output : outputs) {
        auto out_zmq = std::dynamic_pointer_cast<DabOutputZMQ>(output);
        if (out_zmq) {
            // The separator allows the receiver to associate the right
            // metadata with the right ETI frame, since the output gathers
            // four ETI frames into one message
            shared_ptr<OutputMetadata> md_sep =
                make_shared<OutputMetadataSeparation>();
            out_zmq->setMetadata(md_sep);
        }
    }

    // Give the data to the outputs
    for (auto output : outputs) {
        if (output->Write(etiFrame, frame_size) == -1) {
            etiLog.level(error) <<
                "Can't write to output " <<
                output->get_info();
        }
    }

    /**********************************************************************
     ***********   Finalise and send EDI   ********************************
     **********************************************************************/
    if (edi_sender and edi_conf.enabled()) {
        // put tags *ptr, DETI and all subchannels into one TagPacket
        edi_tagpacket.tag_items.push_back(&edi_tagStarPtr);
        edi_tagpacket.tag_items.push_back(&edi_tagDETI);

        for (auto& tag : edi_est_tags) {
            edi_tagpacket.tag_items.push_back(&tag);
        }

        edi_sender->write(edi_tagpacket);

        for (const auto& stat : edi_sender->get_tcp_server_stats()) {
            get_mgmt_server().update_edi_tcp_output_stat(
                    stat.listen_port, stat.stats);
        }
    }

#if _DEBUG
    /**********************************************************************
     ***********   Output a small message *********************************
     **********************************************************************/
    if (m_currentFrame % 100 == 0) {
        if (enableTist) {
            etiLog.log(info, "ETI frame number %i Timestamp: %d + %f",
                    m_currentFrame, edi_time,
                    (timestamp & 0xFFFFFF) / 16384000.0);
        }
        else {
            etiLog.log(info, "ETI frame number %i Time: %d, no TIST",
                    m_currentFrame, edi_time);
        }
    }
#endif

    currentFrame++;
}

void DabMultiplexer::print_info()
{
    // Print settings before starting
    printEnsemble(ensemble);
}


void DabMultiplexer::set_parameter(const std::string& parameter,
               const std::string& value)
{
    if (parameter == "frames") {
        stringstream ss;
        ss << "Parameter '" << parameter <<
            "' of " << get_rc_name() <<
            " is read-only";
        throw ParameterError(ss.str());
    }
    else if (parameter == "tist_offset") {
        m_time.set_tist_offset(std::stod(value));
    }
    else if (parameter == "reload_linking") {
        reload_linking();
    }
    else if (parameter == "fic_repetition_correction") {
        try {
            if (m_fig_carousel_classic)
                m_fig_carousel_classic->set_rate_correction(std::stod(value));
        }
        catch (const runtime_error& e) {
            stringstream ss;
            ss << "Error: " << e.what();
            throw ParameterError(ss.str());
        }
    }
    else if (parameter == "reconfig_stage") {
        // <subchannel>:<bitrate>:<EEP_A|EEP_B>:<level 1-4>
        // <subchannel>:<bitrate>:UEP:<level 1-5>
        vector<string> parts;
        boost::split(parts, value, boost::is_any_of(":"));
        if (parts.size() != 4) {
            throw ParameterError("Expected <subchannel>:<bitrate>:<EEP_A|EEP_B|UEP>:<level>");
        }

        reconfig_change_t change;
        change.uid = parts[0];

        auto sub = std::find_if(ensemble->subchannels.cbegin(), ensemble->subchannels.cend(),
                [&](const shared_ptr<DabSubchannel>& s) { return s->uid == change.uid; });
        if (sub == ensemble->subchannels.cend()) {
            throw ParameterError("No subchannel '" + change.uid + "'");
        }

        int bitrate = 0;
        int level = 0;
        try {
            bitrate = std::stoi(parts[1]);
            level = std::stoi(parts[3]);
        }
        catch (const std::exception&) {
            throw ParameterError("Bitrate and protection level must be integers");
        }

        if (bitrate <= 0 or bitrate % 8 != 0 or bitrate > 1152) {
            throw ParameterError("Bitrate must be a multiple of 8 kbps, 8 to 1152");
        }

        // MPEG Layer II (DAB audio): only the bitrates of ISO/IEC 11172-3
        // (48 kHz) and ISO/IEC 13818-3 (24 kHz) exist, otherwise the encoder
        // cannot produce frames of the sub-channel size.
        if ((*sub)->type == subchannel_type_t::DABAudio) {
            static const std::set<int> mpeg_bitrates = {
                8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160,
                192, 224, 256, 320, 384 };
            if (mpeg_bitrates.count(bitrate) == 0) {
                throw ParameterError("Not an MPEG Layer II bitrate: " + to_string(bitrate) +
                        " (48 kHz: 32-384, 24 kHz: 8-160)");
            }
        }

        change.bitrate = bitrate;
        change.protection.level = level - 1;

        if (parts[2] == "UEP") {
            // EN 300 401 clause 6.2.1, table 8: only some bitrate and level
            // pairs have a UEP profile. Same lookup as prepare_data_inputs(),
            // but an unknown pair is refused rather than turned into EEP.
            if ((*sub)->type != subchannel_type_t::DABAudio) {
                throw ParameterError("UEP is only for MPEG Layer II audio sub-channels");
            }
            if (level < 1 or level > 5) {
                throw ParameterError("UEP protection level must be 1 to 5");
            }
            int index = -1;
            for (int i = 0; i < 64; i++) {
                if (BitRateTable[i] == bitrate and
                        ProtectionLevelTable[i] == change.protection.level) {
                    index = i;
                }
            }
            if (index < 0) {
                throw ParameterError("No UEP profile for " + to_string(bitrate) +
                        " kbps at level " + to_string(level));
            }
            change.protection.form = UEP;
            change.protection.uep.tableIndex = index;
        }
        else if (parts[2] == "EEP_A" or parts[2] == "EEP_B") {
            if (level < 1 or level > 4) {
                throw ParameterError("EEP protection level must be 1 to 4");
            }
            change.protection.form = EEP;
            if (parts[2] == "EEP_A") {
                change.protection.eep.profile = EEP_A;
            }
            else {
                change.protection.eep.profile = EEP_B;
                if (bitrate % 32 != 0) {
                    throw ParameterError("EEP_B needs a bitrate that is a multiple of 32 kbps");
                }
            }
        }
        else {
            throw ParameterError("Protection profile must be EEP_A, EEP_B or UEP");
        }

        lock_guard<mutex> lock(m_reconfig_mutex);

        if (m_reconfig_request != ReconfigMode::None or
                m_reconfig_pending_mode != ReconfigMode::None) {
            throw ParameterError("A reconfiguration is already pending");
        }

        auto staged = m_reconfig_staged;
        auto existing = std::find_if(staged.begin(), staged.end(),
                [&](const reconfig_change_t& c) { return c.uid == change.uid; });
        if (existing != staged.end()) {
            *existing = change;
        }
        else {
            staged.push_back(change);
        }

        // Admission control: the repacked organisation must fit in 864 CU
        const auto next = reconfig_next_subchannels(staged);
        if (not next.empty()) {
            const auto& last = next.back();
            const unsigned total = last->startAddress + last->getSizeCu();
            if (total > 864) {
                throw ParameterError("Does not fit: " + to_string(total) + " CU > 864 CU");
            }
        }

        m_reconfig_staged = std::move(staged);
    }
    else if (parameter == "reconfig_clear") {
        lock_guard<mutex> lock(m_reconfig_mutex);
        if (m_reconfig_request != ReconfigMode::None or
                m_reconfig_pending_mode != ReconfigMode::None) {
            throw ParameterError("A reconfiguration is already pending");
        }
        m_reconfig_staged.clear();
    }
    else if (parameter == "reconfig_apply") {
        // splice | announce[:<lead>[:<flags>]]
        vector<string> parts;
        boost::split(parts, value, boost::is_any_of(":"));

        ReconfigMode mode = ReconfigMode::None;
        unsigned lead = 220;
        int flags = 1;

        if (parts[0] == "splice" and parts.size() == 1) {
            mode = ReconfigMode::Splice;
        }
        else if (parts[0] == "announce" and parts.size() <= 3) {
            mode = ReconfigMode::Announce;
            try {
                if (parts.size() >= 2) {
                    lead = std::stoi(parts[1]);
                }
                if (parts.size() >= 3) {
                    flags = std::stoi(parts[2]);
                }
            }
            catch (const std::exception&) {
                throw ParameterError("Lead and flags must be integers");
            }
            // Rounding up to a 20-CIF boundary adds up to 19 CIFs, and the
            // switch must stay less than 250 CIFs ahead so the occurrence
            // change is unambiguous: 230 + 19 = 249.
            if (lead < 1 or lead > 230) {
                throw ParameterError("Lead must be 1 to 230 CIFs");
            }
            if (flags < 1 or flags > 3) {
                throw ParameterError("Change flags must be 1 to 3");
            }
        }
        else {
            throw ParameterError("Expected 'splice' or 'announce[:<lead>[:<flags>]]'");
        }

        lock_guard<mutex> lock(m_reconfig_mutex);
        if (m_reconfig_request != ReconfigMode::None or
                m_reconfig_pending_mode != ReconfigMode::None) {
            throw ParameterError("A reconfiguration is already pending");
        }
        if (m_reconfig_staged.empty()) {
            throw ParameterError("Nothing staged");
        }
        m_reconfig_request = mode;
        m_reconfig_request_lead = lead;
        m_reconfig_request_flags = flags;
    }
    else if (parameter == "reconfig_state") {
        stringstream ss;
        ss << "Parameter '" << parameter <<
            "' of " << get_rc_name() <<
            " is read-only";
        throw ParameterError(ss.str());
    }
    else {
        stringstream ss;
        ss << "Parameter '" << parameter <<
            "' is not exported by controllable " << get_rc_name();
        throw ParameterError(ss.str());
    }
}

/* Getting a parameter always returns a string. */
const std::string DabMultiplexer::get_parameter(const std::string& parameter) const
{
    stringstream ss;
    if (parameter == "frames") {
        ss << currentFrame;
    }
    else if (parameter == "tist_offset") {
        ss << m_time.tist_offset();
    }
    else if (parameter == "reload_linking") {
        ss << "Parameter '" << parameter <<
            "' is not write-only in controllable " << get_rc_name();
        throw ParameterError(ss.str());
    }
    else if (parameter == "reconfig_stage") {
        lock_guard<mutex> lock(m_reconfig_mutex);
        bool first = true;
        for (const auto& c : m_reconfig_staged) {
            ss << (first ? "" : ",") << reconfig_change_to_string(c);
            first = false;
        }
        if (first) {
            ss << "none";
        }
    }
    else if (parameter == "reconfig_clear" or parameter == "reconfig_apply") {
        ss << "Parameter '" << parameter <<
            "' is write-only in controllable " << get_rc_name();
        throw ParameterError(ss.str());
    }
    else if (parameter == "reconfig_state") {
        lock_guard<mutex> lock(m_reconfig_mutex);
        if (m_reconfig_pending_mode != ReconfigMode::None) {
            ss << "pending " <<
                (m_reconfig_pending_mode == ReconfigMode::Announce ? "announce" : "splice") <<
                " switch_frame=" << m_reconfig_switch_frame <<
                " switch_cif_count=" << (m_reconfig_switch_frame % 5000) <<
                " in=" << (m_reconfig_switch_frame > currentFrame ? m_reconfig_switch_frame - currentFrame : 0) << " CIFs";
        }
        else if (m_reconfig_request != ReconfigMode::None) {
            ss << "requested";
        }
        else {
            ss << "idle staged=" << m_reconfig_staged.size();
        }
        ss << "; last: " << m_reconfig_last_result;
    }
    else if (parameter == "fic_repetition_correction") {
        if (m_fig_carousel_classic) {
            ss << m_fig_carousel_classic->get_rate_correction();
        }
        else {
            ss << "Parameter '" << parameter <<
                "' is not exported when the FIG classic carousel isn't used" << get_rc_name();
            throw ParameterError(ss.str());
        }
    }
    else {
        ss << "Parameter '" << parameter <<
            "' is not exported by controllable " << get_rc_name();
        throw ParameterError(ss.str());
    }
    return ss.str();

}

const json::map_t DabMultiplexer::get_all_values() const
{
    json::map_t map;
    map["frames"] = currentFrame;
    map["tist_offset"] = m_time.tist_offset();
    if (m_fig_carousel_classic) {
        map["fic_repetition_correction"] = m_fig_carousel_classic->get_rate_correction();
    }
    else {
        map["fic_repetition_correction"] = std::nullopt;
    }
    return map;
}


string DabMultiplexer::reconfig_change_to_string(const reconfig_change_t& c)
{
    stringstream ss;
    ss << c.uid << ":" << c.bitrate << ":";
    if (c.protection.form == UEP) {
        ss << "UEP";
    }
    else {
        ss << (c.protection.eep.profile == EEP_A ? "EEP_A" : "EEP_B");
    }
    ss << ":" << (int)(c.protection.level + 1);
    return ss.str();
}

vec_sp_subchannel DabMultiplexer::reconfig_next_subchannels(
        const vector<reconfig_change_t>& changes) const
{
    // Same packing as repack_subchannels(): sub-channels are contiguous, in
    // config order, starting at CU 0, without the dropped ones.
    vec_sp_subchannel next;
    uint16_t address = 0;
    for (const auto& sub : ensemble->subchannels) {
        if (subchannel_dropped(*sub, true)) {
            continue;
        }
        auto copy = make_shared<DabSubchannel>(*sub);
        copy->dropped = false;
        for (const auto& c : changes) {
            if (c.uid == sub->uid) {
                copy->bitrate = c.bitrate;
                copy->protection = c.protection;
            }
        }
        copy->startAddress = address;
        address += copy->getSizeCu();
        next.push_back(copy);
    }
    return next;
}

void DabMultiplexer::process_reconfig()
{
    lock_guard<mutex> lock(m_reconfig_mutex);

    // Schedule a requested reconfiguration
    if (m_reconfig_request != ReconfigMode::None and
            m_reconfig_pending_mode == ReconfigMode::None) {
        const unsigned lead = (m_reconfig_request == ReconfigMode::Announce) ?
            m_reconfig_request_lead : 0;

        // Switch on a 20-CIF boundary: a multiple of 5 (DAB+ superframe) and
        // of 4 (one Mode I transmission frame, and one ZMQ output message),
        // so the switch never falls inside a transmission frame. The CIF
        // count is modulo 5000, a multiple of 20, so this is aligned with the
        // CIF count as well.
        uint64_t switch_frame = currentFrame + lead;
        if (switch_frame % 20 != 0) {
            switch_frame += 20 - (switch_frame % 20);
        }

        m_reconfig_pending_mode = m_reconfig_request;
        m_reconfig_pending = std::move(m_reconfig_staged);
        m_reconfig_staged.clear();
        m_reconfig_switch_frame = switch_frame;
        m_reconfig_request = ReconfigMode::None;

        stringstream changes;
        for (const auto& c : m_reconfig_pending) {
            changes << " " << reconfig_change_to_string(c);
        }

        if (m_reconfig_pending_mode == ReconfigMode::Announce) {
            reconfig_announcement_t ann;
            ann.switch_frame = switch_frame;
            ann.change_flags = m_reconfig_request_flags;
            ann.next_subchannels = reconfig_next_subchannels(m_reconfig_pending);
            ensemble->reconfig_announcement = std::move(ann);
        }

        etiLog.level(info) << "Reconfiguration: " <<
            (m_reconfig_pending_mode == ReconfigMode::Announce ? "announce" : "splice") <<
            " scheduled at frame " << currentFrame <<
            " (CIF count " << currentFrame % 5000 << ")" <<
            ", switch at frame " << switch_frame <<
            " (CIF count " << switch_frame % 5000 <<
            ", occurrence change " << switch_frame % 250 << ")" <<
            ", changes:" << changes.str();
    }

    // Hidden services: apply visibility requests on a 20-CIF boundary, the
    // same boundary as a sub-channel switch. While an announced
    // reconfiguration is pending they wait for its switch frame, so the FIG
    // 0/7 count and service count change once, at the announced frame.
    const bool at_boundary = (currentFrame % 20 == 0);
    const bool announce_pending = (m_reconfig_pending_mode == ReconfigMode::Announce);
    const bool at_switch = (m_reconfig_pending_mode != ReconfigMode::None and
            currentFrame >= m_reconfig_switch_frame);

    // Dropped services and components go with them: a dropped one is
    // hidden as well, and its sub-channel leaves the organisation.
    stringstream visibility;
    bool organisation_changed = false;
    if (at_boundary and (not announce_pending or at_switch)) {
        for (auto& srv : ensemble->services) {
            const bool drop = srv->dropped_request;
            const bool drop_changed = (srv->dropped != drop);
            if (drop_changed) {
                srv->dropped = drop;
                visibility << " " << srv->uid << (drop ? " dropped" : " restored");
            }
            const bool hide = srv->hidden_request or srv->dropped;
            if (srv->hidden != hide) {
                srv->hidden = hide;
                if (not drop_changed) {
                    visibility << " " << srv->uid << (hide ? " hidden" : " shown");
                }
            }
        }
        for (auto& comp : ensemble->components) {
            const bool drop = comp->dropped_request;
            const bool drop_changed = (comp->dropped != drop);
            if (drop_changed) {
                comp->dropped = drop;
                visibility << " " << comp->uid << (drop ? " dropped" : " restored");
            }
            const bool hide = comp->hidden_request or comp->dropped;
            if (comp->hidden != hide) {
                comp->hidden = hide;
                if (not drop_changed) {
                    visibility << " " << comp->uid << (hide ? " hidden" : " shown");
                }
            }
        }
        for (auto& sub : ensemble->subchannels) {
            const bool drop = subchannel_dropped(*sub, false);
            if (sub->dropped != drop) {
                sub->dropped = drop;
                organisation_changed = true;
                visibility << " " << sub->uid << (drop ? " removed" : " added");
            }
        }
    }
    const bool visibility_changed = not visibility.str().empty();

    // Apply at the switch frame
    if (at_switch) {
        stringstream result;
        result << "switched at frame " << currentFrame <<
            " (CIF count " << currentFrame % 5000 << "):";

        for (const auto& c : m_reconfig_pending) {
            for (auto& sub : ensemble->subchannels) {
                if (sub->uid == c.uid) {
                    sub->bitrate = c.bitrate;
                    sub->protection = c.protection;
                    const int br = sub->input->setBitrate(c.bitrate);
                    if (br != c.bitrate) {
                        etiLog.level(warn) << "Reconfiguration: input of " <<
                            sub->uid << " answered bitrate " << br <<
                            " for " << c.bitrate;
                    }
                }
            }
            result << " " << reconfig_change_to_string(c);
        }
        if (visibility_changed) {
            result << ";" << visibility.str();
        }

        const uint16_t address = repack_subchannels();

        if (ensemble->reconfig_counter >= 0) {
            ensemble->reconfig_counter = (ensemble->reconfig_counter + 1) % 1024;
            result << ", FIG 0/7 count " << ensemble->reconfig_counter;
        }
        result << ", " << address << " CU used";

        ensemble->reconfig_announcement.reset();
        m_reconfig_pending.clear();
        m_reconfig_pending_mode = ReconfigMode::None;
        m_reconfig_last_result = result.str();

        etiLog.level(info) << "Reconfiguration: " << m_reconfig_last_result;
    }
    else if (visibility_changed) {
        // Visibility or drop changes alone. The service organisation changed,
        // so FIG 0/7 counts it as a reconfiguration. A dropped or restored
        // sub-channel also moves the ones after it: splice, no FIG 0/0.
        stringstream result;
        result << "services at frame " << currentFrame <<
            " (CIF count " << currentFrame % 5000 << "):" << visibility.str();
        if (ensemble->reconfig_counter >= 0) {
            ensemble->reconfig_counter = (ensemble->reconfig_counter + 1) % 1024;
            result << ", FIG 0/7 count " << ensemble->reconfig_counter;
        }
        result << ", " << ensemble->visible_service_count() << " of " <<
            ensemble->services.size() << " services listed";
        if (organisation_changed) {
            result << ", " << repack_subchannels() << " CU used";
        }
        m_reconfig_last_result = result.str();

        etiLog.level(info) << "Reconfiguration: " << m_reconfig_last_result;
    }
}

bool DabMultiplexer::subchannel_dropped(const DabSubchannel& sub, bool requested) const
{
    bool used = false;
    for (const auto& comp : ensemble->components) {
        if (comp->subchId != sub.id) {
            continue;
        }
        used = true;

        bool service_dropped = false;
        for (const auto& srv : ensemble->services) {
            if (srv->id == comp->serviceId) {
                service_dropped = requested ? srv->dropped_request.load() : srv->dropped;
                break;
            }
        }
        const bool component_dropped = requested ?
            comp->dropped_request.load() : comp->dropped;

        if (not (service_dropped or component_dropped)) {
            return false;
        }
    }
    return used;
}

unsigned DabMultiplexer::planned_cu() const
{
    // The pending changes are applied first, then the staged ones
    auto changes = m_reconfig_pending;
    changes.insert(changes.end(), m_reconfig_staged.cbegin(), m_reconfig_staged.cend());

    const auto next = reconfig_next_subchannels(changes);
    if (next.empty()) {
        return 0;
    }
    const auto& last = next.back();
    return last->startAddress + last->getSizeCu();
}

uint16_t DabMultiplexer::repack_subchannels()
{
    uint16_t address = 0;
    for (auto& sub : ensemble->subchannels) {
        if (sub->dropped) {
            // Not in any FIG or ETI frame. Keep the address in range.
            sub->startAddress = 0;
            continue;
        }
        sub->startAddress = address;
        address += sub->getSizeCu();
    }
    return address;
}

void DabMultiplexer::request_service_drop(DabService& srv, bool drop)
{
    lock_guard<mutex> lock(m_reconfig_mutex);

    // A repeated request changes nothing and always succeeds, so a scheduler
    // can send it again safely.
    if (srv.dropped_request == drop) {
        return;
    }

    // The next organisation sent in FIG 0/1 during an announced
    // reconfiguration was taken when it was scheduled, with the drop
    // requests as they were then. A new request would not match it.
    if (m_reconfig_pending_mode == ReconfigMode::Announce) {
        throw ParameterError("An announced reconfiguration is pending: retry after its switch");
    }

    if (drop) {
        // Rule: a service with a secondary component still in the ensemble
        // can't be dropped, FIG 0/2 needs its primary component.
        for (const auto& comp : ensemble->components) {
            if (comp->serviceId == srv.id and comp->SCIdS != 0 and
                    not comp->dropped_request) {
                throw ParameterError("Secondary component " + comp->uid +
                        " is not dropped: drop it first");
            }
        }
        srv.dropped_request = true;
    }
    else {
        srv.dropped_request = false;
        const unsigned cu = planned_cu();
        if (cu > 864) {
            srv.dropped_request = true;
            throw ParameterError("Does not fit: " + to_string(cu) + " CU > 864 CU");
        }
    }
}

void DabMultiplexer::request_component_drop(DabComponent& comp, bool drop)
{
    lock_guard<mutex> lock(m_reconfig_mutex);

    if (comp.dropped_request == drop) {
        return;
    }

    if (m_reconfig_pending_mode == ReconfigMode::Announce) {
        throw ParameterError("An announced reconfiguration is pending: retry after its switch");
    }

    if (drop) {
        if (comp.SCIdS == 0) {
            throw ParameterError("This is the primary component of its service: "
                    "drop the service instead");
        }
        comp.dropped_request = true;
    }
    else {
        // Rule: a secondary component can't come back without its service
        for (const auto& srv : ensemble->services) {
            if (srv->id == comp.serviceId and srv->dropped_request) {
                throw ParameterError("Its service " + srv->uid +
                        " is dropped: restore the service first");
            }
        }
        comp.dropped_request = false;
        const unsigned cu = planned_cu();
        if (cu > 864) {
            comp.dropped_request = true;
            throw ParameterError("Does not fit: " + to_string(cu) + " CU > 864 CU");
        }
    }
}
