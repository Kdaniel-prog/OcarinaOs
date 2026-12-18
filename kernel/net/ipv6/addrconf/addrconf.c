/* kernel/net/ipv6/addrconf/addrconf.c — IPv6 address autoconfiguration, DAD, lifetimes and source selection on one timer per interface (see docs/kernel/network-stack.md, "IPv6"). */
#include "addrconf.h"
#include "net/ipv6/icmpv6/ndp.h"
#include "net/ipv6/ipv6.h"
#include "net/ipv6/ipv6_route.h"
#include "net/ip/route.h"
#include "net/ipv6/dhcpv6/dhcpv6.h"
#include "net/dns/resolver.h"
#include "lib/crypto/primitives/blake2s.h"
#include "lib/crypto/random.h"
#include "hal/platform/serial.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/heap/heap.h"

#define RT_SCOPE_SITE                 200
#define RETRANSMIT_DEFAULT            1000     /* RFC 4861 RETRANS_TIMER */
#define SOLICITATION_DELAY_MAXIMUM    1000     /* MAX_RTR_SOLICITATION_DELAY */
#define ROUTER_SOLICITATION_INTERVAL  4000     /* RTR_SOLICITATION_INTERVAL */
#define ROUTER_SOLICITATIONS          3        /* MAX_RTR_SOLICITATIONS */
#define DUPLICATE_PROBES              1        /* DupAddrDetectTransmits */
#define IDENTIFIER_RETRIES            3        /* RFC 7217 IDGEN_RETRIES and RFC 8981 TEMP_IDGEN_RETRIES */
#define TWO_HOURS                     7200u    /* RFC 4862 5.5.3 (e) */
#define TEMPORARY_VALID_LIFETIME      172800u  /* RFC 8981 TEMP_VALID_LIFETIME: two days */
#define TEMPORARY_PREFERRED_LIFETIME  86400u   /* TEMP_PREFERRED_LIFETIME: one day */
#define REGENERATE_ADVANCE            5u       /* REGEN_ADVANCE: 2 + retries x transmits x RetransTimer seconds */
#define INFINITE_LIFETIME             0xFFFFFFFFu
#define AUTOCONFIGURED_PREFIX_LENGTH  64
#define USE_TEMPORARY_PREFER          2

static const ip6_t link_local_prefix = { .bytes = { 0xFE, 0x80 } };
static uint8_t stable_secret[IPV6_STABLE_SECRET_BYTES];
static int stable_secret_written, stable_secret_ready;
static int use_temporary = USE_TEMPORARY_PREFER;
static ipv6_address_observer_t address_observer;

static void schedule(ipv6_interface_t *state);

/* ── Helpers ─────────────────────────────────────────────────────────── */

static uint8_t scope_of(const ip6_t *address) {
    if (ip6_is_loopback(address)) return RT_SCOPE_HOST;
    if (ip6_is_link_local(address)) return RT_SCOPE_LINK;
    if (address->bytes[0] == 0xFE && (address->bytes[1] & 0xC0) == 0xC0) return RT_SCOPE_SITE;
    return RT_SCOPE_UNIVERSE;
}

static uint64_t deadline_after(uint64_t now, uint32_t seconds) {
    return seconds == INFINITE_LIFETIME ? 0 : now + (uint64_t)seconds * 1000;
}

static uint32_t seconds_left(uint64_t deadline, uint64_t now) {
    if (!deadline) return INFINITE_LIFETIME;
    return deadline > now ? (uint32_t)((deadline - now) / 1000) : 0;
}

static uint64_t random_delay(uint32_t maximum) { return maximum ? network_random() % maximum : 0; }

static void notify(network_interface_t *interface, const ipv6_address_t *address, int added) {
    if (address_observer) address_observer(interface, address, added);
}

void ipv6_set_address_observer(ipv6_address_observer_t observer) { address_observer = observer; }

ip6_t ipv6_solicited_node(const ip6_t *address) {
    return (ip6_t){ .bytes = { 0xFF, 0x02, [11] = 1, [12] = 0xFF, [13] = address->bytes[13], [14] = address->bytes[14],
                               [15] = address->bytes[15] } };
}

static const uint8_t *secret(void) {
    if (!stable_secret_ready) {
        // Until the setup writes a persistent stable_secret, a boot-random one keeps addresses stable per boot.
        random_bytes(stable_secret, sizeof(stable_secret));
        stable_secret_ready = 1;
    }
    return stable_secret;
}

/* RFC 7217 5: F(Prefix, Net_Iface, Network_ID, DAD_Counter, secret_key) with BLAKE2s as the PRF; reserved IIDs (RFC 5453) are skipped. */
static void stable_address(const network_interface_t *interface, const ip6_t *prefix, uint8_t *dad_counter, ip6_t *address) {
    for (;;) {
        blake2s_state_t hash;
        uint8_t digest[BLAKE2S_HASH_BYTES];
        blake2s_initialize(&hash);
        blake2s_update(&hash, secret(), IPV6_STABLE_SECRET_BYTES);
        blake2s_update(&hash, prefix->bytes, 8);
        blake2s_update(&hash, interface->mac_address, MAC_ADDRESS_LENGTH);
        blake2s_update(&hash, dad_counter, 1);
        blake2s_final(&hash, digest);
        *address = *prefix;
        memory_copy(address->bytes + 8, digest, 8);
        int reserved = !address->quads[1] || (address->words[2] == htonl(0xFDFFFFFF) && address->bytes[12] == 0xFF &&
                                              address->bytes[13] == 0xFF && address->bytes[14] == 0xFF && address->bytes[15] >= 0x80);
        if (!reserved) return;
        (*dad_counter)++;
    }
}

/* RFC 8981 3.3.1: a random interface identifier. */
static void temporary_address(const ip6_t *prefix, ip6_t *address) {
    *address = *prefix;
    do random_bytes(address->bytes + 8, 8); while (!address->quads[1]);
}

/* ── Address table ───────────────────────────────────────────────────── */

static ipv6_interface_t *state_create(network_interface_t *interface);

static ipv6_address_t *address_lookup(ipv6_interface_t *state, const ip6_t *address) {
    for (int index = 0; index < state->address_count; index++)
        if (ip6_equal(&state->addresses[index].address, address)) return &state->addresses[index];
    return NULL;
}

const ipv6_address_t *ipv6_address_find(const network_interface_t *interface, const ip6_t *address) {
    return interface->ipv6 ? address_lookup(interface->ipv6, address) : NULL;
}

static int usable(const ipv6_address_t *address) { return !(address->flags & (IFA_F_TENTATIVE | IFA_F_DADFAILED)); }

network_interface_t *ipv6_address_owner(const ip6_t *address) {
    for (int position = 0; position < network_interface_count(); position++) {
        network_interface_t *interface = network_interface_at(position);
        const ipv6_address_t *found = ipv6_address_find(interface, address);
        if (found && usable(found)) return interface;
    }
    return NULL;
}

const ipv6_address_t *ipv6_link_local_address(const network_interface_t *interface) {
    if (!interface->ipv6) return NULL;
    for (int index = 0; index < interface->ipv6->address_count; index++) {
        const ipv6_address_t *address = &interface->ipv6->addresses[index];
        if (ip6_is_link_local(&address->address) && usable(address)) return address;
    }
    return NULL;
}

int ipv6_interface_listens(const network_interface_t *interface, const ip6_t *group) {
    static const ip6_t all_nodes = { .bytes = { 0xFF, 0x02, [15] = 1 } };
    if (ip6_equal(group, &all_nodes)) return 1;
    if (!interface->ipv6) return 0;
    for (int index = 0; index < interface->ipv6->address_count; index++) {
        ip6_t solicited = ipv6_solicited_node(&interface->ipv6->addresses[index].address);
        if (ip6_equal(group, &solicited)) return 1;
    }
    return 0;
}

/* The connected route of a configured address (Linux addrconf_prefix_route), unless it is a host address. */
static ipv6_route_t prefix_route(const network_interface_t *interface, const ipv6_address_t *address) {
    ipv6_route_t route = { .prefix_length = address->prefix_length, .protocol = RTPROT_KERNEL,
                           .metric = IPV6_ROUTE_METRIC_ADDRESS_CONFIGURATION, .interface_index = interface->index };
    for (int byte = 0; byte < 16; byte++) {
        int bits = address->prefix_length - byte * 8;
        route.destination.bytes[byte] = (uint8_t)(bits >= 8 ? address->address.bytes[byte] : bits <= 0 ? 0
                                                  : address->address.bytes[byte] & (0xFF00 >> bits));
    }
    return route;
}

static int has_prefix_route(const network_interface_t *interface, const ipv6_address_t *address) {
    return interface->hardware_type == ARPHRD_LOOPBACK ? address->prefix_length == 128
         : address->prefix_length < 128 && !(address->flags & IFA_F_NOPREFIXROUTE);
}

static void address_delete(network_interface_t *interface, ipv6_address_t *address) {
    ipv6_interface_t *state = interface->ipv6;
    ipv6_address_t removed = *address;
    *address = state->addresses[--state->address_count];
    if (has_prefix_route(interface, &removed)) {
        ipv6_route_t route = prefix_route(interface, &removed);
        ipv6_route_remove(&route);
    }
    notify(interface, &removed, 0);
}

/* RFC 8981 3.5: a full table gives up its oldest deprecated temporary address. */
static ipv6_address_t *free_slot(network_interface_t *interface) {
    ipv6_interface_t *state = interface->ipv6;
    if (state->address_count < IPV6_ADDRESSES_MAXIMUM) return &state->addresses[state->address_count++];
    ipv6_address_t *oldest = NULL;
    for (int index = 0; index < state->address_count; index++) {
        ipv6_address_t *candidate = &state->addresses[index];
        if ((candidate->flags & IFA_F_TEMPORARY) && (candidate->flags & IFA_F_DEPRECATED) && (!oldest || candidate->created < oldest->created))
            oldest = candidate;
    }
    if (!oldest) return NULL;
    address_delete(interface, oldest);
    return &state->addresses[state->address_count++];
}

static void start_duplicate_detection(network_interface_t *interface, ipv6_address_t *address, uint64_t now) {
    if ((address->flags & IFA_F_NODAD) || interface->hardware_type == ARPHRD_LOOPBACK) { address->flags &= ~IFA_F_TENTATIVE; return; }
    address->flags |= IFA_F_TENTATIVE;
    address->dad_probes_sent = 0;
    address->dad_deadline = now + random_delay(SOLICITATION_DELAY_MAXIMUM);   // RFC 4862 5.4.2
    interface->ipv6->report_at = now + random_delay(SOLICITATION_DELAY_MAXIMUM);   // join the solicited-node group (RFC 3810 6.1)
    interface->ipv6->report_answers_query = 0;
}

static void set_lifetimes(ipv6_address_t *address, uint32_t valid, uint32_t preferred, uint64_t now) {
    address->valid_until = deadline_after(now, valid);
    address->preferred_until = deadline_after(now, preferred);
    if (address->preferred_until > now || !address->preferred_until) address->flags &= ~IFA_F_DEPRECATED;
    address->updated = now;
}

static ipv6_address_t *address_insert(network_interface_t *interface, const ipv6_address_request_t *request) {
    ipv6_address_t *address = free_slot(interface);
    if (!address) return NULL;
    uint64_t now = network_milliseconds();
    memory_set(address, 0, sizeof(*address));
    address->address = request->address;
    address->prefix_length = request->prefix_length;
    address->scope = scope_of(&request->address);
    address->origin = request->origin;
    address->flags = request->flags;
    address->created = now;
    set_lifetimes(address, request->valid_lifetime, request->preferred_lifetime, now);
    if (request->valid_lifetime == INFINITE_LIFETIME && request->origin == IPV6_ORIGIN_STATIC) address->flags |= IFA_F_PERMANENT;
    start_duplicate_detection(interface, address, now);
    if (has_prefix_route(interface, address)) {
        ipv6_route_t route = prefix_route(interface, address);
        ipv6_route_add(&route);
    }
    notify(interface, address, 1);
    schedule(interface->ipv6);
    return address;
}

int ipv6_address_add(network_interface_t *interface, const ipv6_address_request_t *request) {
    const ip6_t *address = &request->address;
    if (request->prefix_length > 128 || ip6_is_unspecified(address) || ip6_is_multicast(address) || ip6_is_v4_mapped(address)) return -EINVAL;
    if (!interface->ipv6 && !state_create(interface)) return -ENOMEM;
    if (address_lookup(interface->ipv6, address)) return -EEXIST;
    return address_insert(interface, request) ? 0 : -ENOSPC;
}

int ipv6_address_update(network_interface_t *interface, const ipv6_address_request_t *request) {
    ipv6_address_t *found = interface->ipv6 ? address_lookup(interface->ipv6, &request->address) : NULL;
    if (!found) return -EADDRNOTAVAIL;
    set_lifetimes(found, request->valid_lifetime, request->preferred_lifetime, network_milliseconds());
    notify(interface, found, 1);
    schedule(interface->ipv6);
    return 0;
}

int ipv6_address_remove(network_interface_t *interface, const ip6_t *address) {
    ipv6_address_t *found = interface->ipv6 ? address_lookup(interface->ipv6, address) : NULL;
    if (!found) return -EADDRNOTAVAIL;
    address_delete(interface, found);
    schedule(interface->ipv6);
    return 0;
}

/* ── Duplicate address detection ─────────────────────────────────────── */

static void log_address(const network_interface_t *interface, const char *what, const ip6_t *address) {
    char text[48];
    ipv6_address_to_text(address, text, sizeof(text));
    serial_puts("[IPv6] "); serial_puts(interface->name); serial_puts(what); serial_puts(text); serial_puts("\n");
}

/* RFC 7217 6 and RFC 8981 3.3.2: a conflicting autoconfigured address is made again, at most IDENTIFIER_RETRIES times. */
void addrconf_duplicate_detected(network_interface_t *interface, const ip6_t *conflicting) {
    ipv6_address_t *address = interface->ipv6 ? address_lookup(interface->ipv6, conflicting) : NULL;
    if (!address || !(address->flags & IFA_F_TENTATIVE)) return;
    log_address(interface, ": duplicate address ", conflicting);
    int regenerable = address->origin == IPV6_ORIGIN_AUTOCONFIGURED || address->origin == IPV6_ORIGIN_LINK_LOCAL ||
                      address->origin == IPV6_ORIGIN_TEMPORARY;
    if (!regenerable || address->dad_counter >= IDENTIFIER_RETRIES) {
        address->flags |= IFA_F_DADFAILED;
        address->dad_deadline = 0;
        notify(interface, address, 1);
        schedule(interface->ipv6);
        return;
    }
    ipv6_address_t old = *address;
    address->dad_counter++;
    if (address->origin == IPV6_ORIGIN_TEMPORARY) temporary_address(&old.address, &address->address);
    else stable_address(interface, &old.address, &address->dad_counter, &address->address);
    notify(interface, &old, 0);
    start_duplicate_detection(interface, address, network_milliseconds());
    notify(interface, address, 1);
    schedule(interface->ipv6);
}

static void duplicate_detection_step(network_interface_t *interface, ipv6_address_t *address, uint64_t now) {
    ipv6_interface_t *state = interface->ipv6;
    if (address->dad_probes_sent < DUPLICATE_PROBES) {
        ndp_send_duplicate_probe(interface, &address->address);
        address->dad_probes_sent++;
        address->dad_deadline = now + (state->retransmit_milliseconds ? state->retransmit_milliseconds : RETRANSMIT_DEFAULT);
        return;
    }
    address->flags &= ~IFA_F_TENTATIVE;
    address->dad_deadline = 0;
    notify(interface, address, 1);
    if (address->origin == IPV6_ORIGIN_LINK_LOCAL) {
        // RFC 4861 6.3.7: solicit routers once the link-local address is usable; report again from it.
        state->router_solicitations_left = ROUTER_SOLICITATIONS;
        state->router_solicitation_at = now + random_delay(SOLICITATION_DELAY_MAXIMUM);
        state->report_at = now;
    }
}

/* ── Timer ───────────────────────────────────────────────────────────── */

static uint64_t earliest(uint64_t current, uint64_t candidate) {
    return candidate && (!current || candidate < current) ? candidate : current;
}

static void schedule(ipv6_interface_t *state) {
    uint64_t next = earliest(state->router_solicitation_at, state->report_at);
    for (int index = 0; index < state->address_count; index++) {
        const ipv6_address_t *address = &state->addresses[index];
        next = earliest(next, address->dad_deadline);
        next = earliest(next, address->valid_until);
        next = earliest(next, address->regenerate_at);
        if (!(address->flags & IFA_F_DEPRECATED)) next = earliest(next, address->preferred_until);
    }
    if (next) network_timer_arm(&state->timer, next);
    else network_timer_cancel(&state->timer);
}

static void temporary_create(network_interface_t *interface, const ipv6_address_t *stable, uint64_t now);

/* Lifetime events of one address; returns 0 when the address was removed. */
static int address_events(network_interface_t *interface, ipv6_address_t *address, uint64_t now) {
    if (address->valid_until && address->valid_until <= now) { address_delete(interface, address); return 0; }
    if (address->dad_deadline && address->dad_deadline <= now) duplicate_detection_step(interface, address, now);
    if (address->preferred_until && address->preferred_until <= now && !(address->flags & IFA_F_DEPRECATED)) {
        address->flags |= IFA_F_DEPRECATED;
        notify(interface, address, 1);
    }
    if (address->regenerate_at && address->regenerate_at <= now) {
        address->regenerate_at = 0;
        for (int index = 0; index < interface->ipv6->address_count; index++) {
            const ipv6_address_t *stable = &interface->ipv6->addresses[index];
            if (stable->origin == IPV6_ORIGIN_AUTOCONFIGURED && ip6_prefix_equal(&stable->address, &address->address, 64)) {
                temporary_create(interface, stable, now);
                break;
            }
        }
    }
    return 1;
}

static void state_timer_expired(network_timer_t *timer) {
    ipv6_interface_t *state = NETWORK_CONTAINER(timer, ipv6_interface_t, timer);
    network_interface_t *interface = network_interface_find(state->interface_index);
    if (!interface) return;
    uint64_t now = network_milliseconds();
    for (int index = 0; index < state->address_count;)
        if (address_events(interface, &state->addresses[index], now)) index++;
    if (state->router_solicitation_at && state->router_solicitation_at <= now) {
        ndp_send_router_solicitation(interface);
        state->router_solicitation_at = --state->router_solicitations_left > 0 ? now + ROUTER_SOLICITATION_INTERVAL : 0;
    }
    if (state->report_at && state->report_at <= now) {
        state->report_at = 0;
        mld_send_report(interface, state->report_answers_query);
    }
    schedule(state);
}

void addrconf_schedule_report(network_interface_t *interface, uint32_t maximum_delay) {
    ipv6_interface_t *state = interface->ipv6;
    if (!state || !state->running) return;
    uint64_t at = network_milliseconds() + random_delay(maximum_delay);
    if (!state->report_at || at < state->report_at) state->report_at = at;
    state->report_answers_query = 1;
    schedule(state);
}

/* ── Interfaces ──────────────────────────────────────────────────────── */

static ipv6_interface_t *state_create(network_interface_t *interface) {
    ipv6_interface_t *state = kmalloc(sizeof(ipv6_interface_t));
    if (!state) return NULL;
    memory_set(state, 0, sizeof(ipv6_interface_t));
    state->interface_index = interface->index;
    network_timer_initialize(&state->timer, state_timer_expired);
    interface->ipv6 = state;
    return state;
}

void addrconf_initialize(void) {
    network_interface_t *loopback = network_interface_loopback();
    if (!state_create(loopback)) return;
    loopback->ipv6->running = 1;
    ipv6_address_request_t request = { .address = { .bytes[15] = 1 }, .prefix_length = 128, .origin = IPV6_ORIGIN_STATIC,
                                       .valid_lifetime = INFINITE_LIFETIME, .preferred_lifetime = INFINITE_LIFETIME };
    address_insert(loopback, &request);
}

static void link_local_create(network_interface_t *interface) {
    ipv6_address_request_t request = { .prefix_length = AUTOCONFIGURED_PREFIX_LENGTH, .origin = IPV6_ORIGIN_LINK_LOCAL,
                                       .flags = IFA_F_STABLE_PRIVACY | IFA_F_PERMANENT, .valid_lifetime = INFINITE_LIFETIME,
                                       .preferred_lifetime = INFINITE_LIFETIME };
    uint8_t dad_counter = 0;
    stable_address(interface, &link_local_prefix, &dad_counter, &request.address);
    ipv6_address_t *address = address_insert(interface, &request);
    if (address) address->dad_counter = dad_counter;
}

static void interface_start(network_interface_t *interface) {
    ipv6_interface_t *state = interface->ipv6;
    uint64_t now = network_milliseconds();
    state->running = 1;
    state->desync_milliseconds = (uint32_t)random_delay(TEMPORARY_PREFERRED_LIFETIME / 10 * 4 * 1000);   // MAX_DESYNC_FACTOR
    for (int index = 0; index < state->address_count; index++) start_duplicate_detection(interface, &state->addresses[index], now);
    if (!ipv6_link_local_address(interface)) link_local_create(interface);
    schedule(state);
}

/* Linux addrconf_ifdown: a lost carrier or a downed interface forgets every address, route and lease of the link. */
static void interface_stop(network_interface_t *interface) {
    ipv6_interface_t *state = interface->ipv6;
    state->running = 0;
    while (state->address_count) address_delete(interface, &state->addresses[state->address_count - 1]);
    ipv6_route_remove_interface(interface, 0);
    dhcpv6_interface_stopped(interface);
    resolver_set(interface, RESOLVER_SOURCE_ROUTER_ADVERTISEMENT, &(resolver_contribution_t){ NULL, 0, NULL, 0 });
    state->router_solicitation_at = state->report_at = 0;
    state->hop_limit = 0;
    state->mtu = state->retransmit_milliseconds = 0;
    state->managed = state->other_configuration = 0;
    schedule(state);
}

void addrconf_interface_changed(network_interface_t *interface) {
    if (interface->hardware_type == ARPHRD_LOOPBACK) return;
    int running = network_interface_is_running(interface);
    if (running && !interface->ipv6 && !state_create(interface)) return;
    if (!interface->ipv6 || running == interface->ipv6->running) return;
    if (running) interface_start(interface);
    else interface_stop(interface);
}

void addrconf_hardware_address_changed(network_interface_t *interface) {
    if (!interface->ipv6 || !interface->ipv6->running) return;
    interface_stop(interface);
    interface_start(interface);
}

void addrconf_interface_removed(network_interface_t *interface) {
    if (!interface->ipv6) return;
    interface_stop(interface);
    network_timer_cancel(&interface->ipv6->timer);
    kfree(interface->ipv6);
    interface->ipv6 = NULL;
}

/* ── Router advertisements ───────────────────────────────────────────── */

void addrconf_router_advertisement(network_interface_t *interface, const addrconf_advertisement_t *advertisement) {
    ipv6_interface_t *state = interface->ipv6;
    if (!state || !state->running) return;
    if (advertisement->hop_limit) state->hop_limit = advertisement->hop_limit;
    if (advertisement->retransmit_milliseconds) state->retransmit_milliseconds = advertisement->retransmit_milliseconds;
    if (advertisement->mtu >= IPV6_MINIMUM_MTU && advertisement->mtu <= interface->mtu) state->mtu = advertisement->mtu;
    ipv6_route_t route = { .gateway = advertisement->router, .protocol = RTPROT_RA, .metric = IPV6_ROUTE_METRIC_USER,
                           .interface_index = interface->index,
                           .expires = deadline_after(network_milliseconds(), advertisement->router_lifetime) };
    if (advertisement->router_lifetime) ipv6_route_add(&route);
    else ipv6_route_remove(&route);
    state->router_solicitations_left = 0;
    state->router_solicitation_at = 0;
    state->managed = advertisement->managed;
    state->other_configuration = advertisement->other_configuration;
    dhcpv6_configure(interface, advertisement->managed, advertisement->other_configuration);
    schedule(state);
}

/* RFC 8981 3.4: a temporary address lives at most two days, is preferred at most a day less DESYNC_FACTOR, and is
   regenerated REGEN_ADVANCE seconds before it stops being preferred. */
static void temporary_lifetimes(const ipv6_interface_t *state, const ipv6_address_t *stable, uint64_t created, uint32_t lifetimes[2]) {
    uint64_t now = network_milliseconds();
    uint32_t age = (uint32_t)((now - created) / 1000);
    uint32_t desync = state->desync_milliseconds / 1000;
    uint32_t valid_maximum = TEMPORARY_VALID_LIFETIME > age ? TEMPORARY_VALID_LIFETIME - age : 0;
    uint32_t preferred_maximum = TEMPORARY_PREFERRED_LIFETIME - desync > age ? TEMPORARY_PREFERRED_LIFETIME - desync - age : 0;
    uint32_t valid = seconds_left(stable->valid_until, now), preferred = seconds_left(stable->preferred_until, now);
    lifetimes[0] = valid < valid_maximum ? valid : valid_maximum;
    lifetimes[1] = preferred < preferred_maximum ? preferred : preferred_maximum;
}

static void temporary_create(network_interface_t *interface, const ipv6_address_t *stable, uint64_t now) {
    if (!use_temporary) return;
    uint32_t lifetimes[2];
    temporary_lifetimes(interface->ipv6, stable, now, lifetimes);
    if (lifetimes[1] <= REGENERATE_ADVANCE) return;   // RFC 8981 3.4 step 5
    ipv6_address_request_t request = { .prefix_length = AUTOCONFIGURED_PREFIX_LENGTH, .origin = IPV6_ORIGIN_TEMPORARY,
                                       .flags = IFA_F_TEMPORARY | IFA_F_NOPREFIXROUTE, .valid_lifetime = lifetimes[0],
                                       .preferred_lifetime = lifetimes[1] };
    temporary_address(&stable->address, &request.address);
    ipv6_address_t *address = address_insert(interface, &request);
    if (address) address->regenerate_at = address->preferred_until - (uint64_t)REGENERATE_ADVANCE * 1000;
}

/* RFC 4862 5.5.3 (e): advertised lifetimes shorten a valid lifetime only down to two hours. */
static uint32_t valid_lifetime_update(const ipv6_address_t *address, uint32_t received, uint64_t now) {
    uint32_t remaining = seconds_left(address->valid_until, now);
    if (received == INFINITE_LIFETIME || received > TWO_HOURS || received > remaining) return received;
    if (remaining <= TWO_HOURS) return remaining;
    return TWO_HOURS;
}

static void prefix_refresh(network_interface_t *interface, ipv6_address_t *stable, const addrconf_prefix_t *prefix) {
    uint64_t now = network_milliseconds();
    set_lifetimes(stable, valid_lifetime_update(stable, prefix->valid_lifetime, now), prefix->preferred_lifetime, now);
    notify(interface, stable, 1);
    for (int index = 0; index < interface->ipv6->address_count; index++) {
        ipv6_address_t *temporary = &interface->ipv6->addresses[index];
        if (temporary->origin != IPV6_ORIGIN_TEMPORARY || !ip6_prefix_equal(&temporary->address, &prefix->prefix, 64)) continue;
        uint32_t lifetimes[2];
        temporary_lifetimes(interface->ipv6, stable, temporary->created, lifetimes);
        set_lifetimes(temporary, lifetimes[0], lifetimes[1], now);
    }
}

static void prefix_autoconfigure(network_interface_t *interface, const addrconf_prefix_t *prefix) {
    for (int index = 0; index < interface->ipv6->address_count; index++) {
        ipv6_address_t *existing = &interface->ipv6->addresses[index];
        if (existing->origin == IPV6_ORIGIN_AUTOCONFIGURED && ip6_prefix_equal(&existing->address, &prefix->prefix, 64)) {
            prefix_refresh(interface, existing, prefix);
            return;
        }
    }
    if (!prefix->valid_lifetime) return;
    ipv6_address_request_t request = { .prefix_length = AUTOCONFIGURED_PREFIX_LENGTH, .origin = IPV6_ORIGIN_AUTOCONFIGURED,
                                       .flags = IFA_F_STABLE_PRIVACY | IFA_F_MANAGETEMPADDR | IFA_F_NOPREFIXROUTE,
                                       .valid_lifetime = prefix->valid_lifetime, .preferred_lifetime = prefix->preferred_lifetime };
    uint8_t dad_counter = 0;
    stable_address(interface, &prefix->prefix, &dad_counter, &request.address);
    ipv6_address_t *stable = address_insert(interface, &request);
    if (!stable) return;
    stable->dad_counter = dad_counter;
    log_address(interface, ": SLAAC address ", &stable->address);
    temporary_create(interface, stable, network_milliseconds());
}

void addrconf_prefix(network_interface_t *interface, const addrconf_prefix_t *prefix) {
    if (!interface->ipv6 || !interface->ipv6->running || ip6_is_link_local(&prefix->prefix)) return;
    if (prefix->preferred_lifetime > prefix->valid_lifetime) return;   // RFC 4862 5.5.3 (c)
    if (prefix->on_link) {
        ipv6_route_t route = { .destination = prefix->prefix, .prefix_length = prefix->prefix_length, .protocol = RTPROT_RA,
                               .metric = IPV6_ROUTE_METRIC_ADDRESS_CONFIGURATION, .interface_index = interface->index,
                               .expires = deadline_after(network_milliseconds(), prefix->valid_lifetime) };
        if (prefix->valid_lifetime) ipv6_route_add(&route);
        else ipv6_route_remove(&route);
    }
    if (prefix->autonomous && prefix->prefix_length == AUTOCONFIGURED_PREFIX_LENGTH) prefix_autoconfigure(interface, prefix);
    schedule(interface->ipv6);
}

/* ── RFC 6724 source address selection ───────────────────────────────── */

/* The default policy table of RFC 6724 2.1: longest matching prefix gives the label. */
static int label_of(const ip6_t *address) {
    static const struct { uint8_t prefix[4]; uint8_t length; uint8_t label; } policies[] = {
        { { 0x20, 0x02 }, 16, 2 }, { { 0x20, 0x01, 0, 0 }, 32, 5 }, { { 0xFC }, 7, 13 }, { { 0xFE, 0xC0 }, 10, 11 },
        { { 0x3F, 0xFE }, 16, 12 },
    };
    if (ip6_is_loopback(address)) return 0;
    if (ip6_is_v4_mapped(address)) return 4;
    if (!address->quads[0] && !address->words[2]) return 3;
    for (uint32_t index = 0; index < sizeof(policies) / sizeof(policies[0]); index++) {
        ip6_t prefix = { .bytes = { policies[index].prefix[0], policies[index].prefix[1], policies[index].prefix[2], policies[index].prefix[3] } };
        if (ip6_prefix_equal(address, &prefix, policies[index].length)) return policies[index].label;
    }
    return 1;
}

/* RFC 4291 2.7 scope values: multicast carries its own, link-local and loopback are 2, site-local 5, the rest global 14. */
static int scope_value(const ip6_t *address) {
    if (ip6_is_multicast(address)) return address->bytes[1] & 0xF;
    uint8_t scope = scope_of(address);
    return scope == RT_SCOPE_UNIVERSE ? 14 : scope == RT_SCOPE_SITE ? 5 : 2;
}

static int common_prefix_length(const ip6_t *first, const ip6_t *second) {
    int length = 0;
    while (length < 128 && ip6_prefix_equal(first, second, (uint8_t)(length + 1))) length++;
    return length;
}

/* > 0 when first is the better source for destination (rules 1, 2, 3, 6, 7 and 8; one interface makes rules 4 and 5 moot). */
static int source_compare(const ipv6_address_t *first, const ipv6_address_t *second, const ip6_t *destination) {
    if (ip6_equal(&first->address, destination) != ip6_equal(&second->address, destination)) return ip6_equal(&first->address, destination) ? 1 : -1;
    int first_scope = scope_value(&first->address), second_scope = scope_value(&second->address), wanted = scope_value(destination);
    if (first_scope != second_scope)
        return first_scope < second_scope ? (first_scope < wanted ? -1 : 1) : (second_scope < wanted ? 1 : -1);
    int first_deprecated = (first->flags & IFA_F_DEPRECATED) != 0, second_deprecated = (second->flags & IFA_F_DEPRECATED) != 0;
    if (first_deprecated != second_deprecated) return first_deprecated ? -1 : 1;
    int label = label_of(destination);
    if ((label_of(&first->address) == label) != (label_of(&second->address) == label)) return label_of(&first->address) == label ? 1 : -1;
    int first_temporary = (first->flags & IFA_F_TEMPORARY) != 0, second_temporary = (second->flags & IFA_F_TEMPORARY) != 0;
    if (use_temporary >= USE_TEMPORARY_PREFER && first_temporary != second_temporary) return first_temporary ? 1 : -1;
    return common_prefix_length(&first->address, destination) - common_prefix_length(&second->address, destination);
}

int ipv6_select_source(const ip6_t *destination, network_interface_t *interface, ip6_t *source) {
    if (interface->hardware_type == ARPHRD_LOOPBACK) {
        *source = ipv6_address_owner(destination) ? *destination : ip6_loopback();
        return 0;
    }
    const ipv6_address_t *best = NULL;
    for (int index = 0; interface->ipv6 && index < interface->ipv6->address_count; index++) {
        const ipv6_address_t *candidate = &interface->ipv6->addresses[index];
        if (usable(candidate) && (!best || source_compare(candidate, best, destination) > 0)) best = candidate;
    }
    if (!best) return -EADDRNOTAVAIL;
    *source = best->address;
    return 0;
}

/* ── Settings ────────────────────────────────────────────────────────── */

void addrconf_set_stable_secret(const uint8_t new_secret[IPV6_STABLE_SECRET_BYTES]) {
    memory_copy(stable_secret, new_secret, IPV6_STABLE_SECRET_BYTES);
    stable_secret_ready = stable_secret_written = 1;
}

int addrconf_get_stable_secret(uint8_t copy[IPV6_STABLE_SECRET_BYTES]) {
    if (!stable_secret_written) return -EIO;   // Linux reports an unset stable_secret as EIO
    memory_copy(copy, stable_secret, IPV6_STABLE_SECRET_BYTES);
    return 0;
}

void addrconf_set_use_temporary(int mode) { use_temporary = mode < 0 ? 0 : mode > USE_TEMPORARY_PREFER ? USE_TEMPORARY_PREFER : mode; }
int  addrconf_use_temporary(void) { return use_temporary; }
