#define main BridgeApplicationMain
#import "source/bridge.m"
#undef main

@implementation Bridge (LEDTests)
- (uint8_t)ledMask { return atomic_load(&_footswitchLEDs); }
@end

@interface RecordingBridge : Bridge
@property NSMutableArray<NSArray<NSNumber *> *> *sent;
@property OSStatus result;
@end

@implementation RecordingBridge
- (OSStatus)sendControl:(UInt32)controller value:(UInt32)value
{
    [self.sent addObject:@[@(controller), @(value)]];
    return self.result;
}
@end

static LEDFeedback packetFeedback(const UInt32 *words, UInt32 count)
{
    MIDIEventList list;
    MIDIEventPacket *packet = MIDIEventListInit(&list, kMIDIProtocol_1_0);
    if (!MIDIEventListAdd(&list, sizeof(list), packet, 0, count, words))
        abort();
    return parseFeedback(&list);
}

static void testFeedback(void)
{
    const UInt32 invalid[] = {MIDI1UPControlChange(0, 0, 20, 127),
                              MIDI1UPControlChange(0, 15, 26, 0),
                              MIDI1UPControlChange(0, 15, 27, 127),
                              MIDI1UPControlChange(0, 15, 21, 64),
                              MIDI1UPNoteOn(0, 15, 20, 127)};
    if (packetFeedback(invalid, 5).valid) abort();
    const UInt32 repeat[] = {MIDI1UPControlChange(0, 15, 22, 127), MIDI1UPControlChange(0, 15, 22, 0)};
    const LEDFeedback last = packetFeedback(repeat, 2);
    if (last.valid != 4 || last.on) abort();

    RecordingBridge *bridge = [RecordingBridge new];
    bridge.sent = [NSMutableArray array];
    [bridge setValue:@1 forKey:@"_source"];
    for (unsigned mask = 0; mask < 64; ++mask) {
        UInt32 words[FootswitchCount];
        for (unsigned i = 0; i < FootswitchCount; ++i)
            words[i] = MIDI1UPControlChange(0, 15, 20 + i, mask & (1u << i) ? 127 : 0);
        [bridge applyFeedback:packetFeedback(words, FootswitchCount)];
        if (bridge.ledMask != mask || bridge.sent.count) abort();
        for (unsigned i = 0; i < FootswitchCount; ++i) {
            [bridge emit:i physical:YES];
            NSArray *expected = @[@(20 + i), @(mask & (1u << i) ? 0 : 127)];
            if (![bridge.sent.lastObject isEqualToArray:expected]) abort();
        }
        if (bridge.ledMask != (mask ^ 63) || bridge.sent.count != 6) abort();
        [bridge.sent removeAllObjects];
    }
    [bridge setValue:@63 forKey:@"_alwaysOnMask"];
    [bridge applyFeedback:(LEDFeedback){63, 63}];
    if (bridge.ledMask || bridge.sent.count) abort();
    puts("Verified 64 feedback masks, no MIDI echo, inverse presses and Always On isolation.");
}

int main(void)
{
    @autoreleasepool {
        testFeedback();
        for (unsigned mask = 0; mask < (1u << FootswitchCount); ++mask) {
            RecordingBridge *bridge = [RecordingBridge new];
            bridge.sent = [NSMutableArray array];
            [bridge setValue:@1 forKey:@"_source"];
            [bridge setValue:@(mask) forKey:@"_alwaysOnMask"];
            NSMutableArray *expected = [NSMutableArray array];
            for (unsigned index = 0; index < FootswitchCount; ++index) {
                for (unsigned press = 0; press < 4; ++press) {
                    [bridge emit:index physical:YES];
                    unsigned value = ((mask & (1u << index)) || !(press % 2)) ? 127 : 0;
                    [expected addObject:@[@(20 + index), @(value)]];
                }
            }
            // The toe switch uses the seventh control and stays in toggle mode.
            [bridge emit:6 physical:YES];
            [bridge emit:6 physical:YES];
            [expected addObjectsFromArray:@[@[@26, @127], @[@26, @0]]];

            if (![bridge.sent isEqualToArray:expected]) {
                NSLog(@"Incorrect switch events for mask %u: %@", mask, bridge.sent);
                return 1;
            }
        }

        RecordingBridge *bridge = [RecordingBridge new];
        bridge.sent = [NSMutableArray array];
        [bridge setValue:@1 forKey:@"_source"];
        [bridge emit:2 physical:YES];
        [bridge setValue:@4 forKey:@"_alwaysOnMask"];
        [bridge emit:2 physical:YES];
        [bridge emit:2 physical:YES];
        [bridge setValue:@0 forKey:@"_alwaysOnMask"];
        bridge.result = -1;
        [bridge emit:2 physical:YES];
        bridge.result = noErr;
        [bridge emit:2 physical:YES];
        [bridge emit:2 physical:YES];
        NSArray *expected = @[@[@22, @127], @[@22, @127], @[@22, @127],
                              @[@22, @0], @[@22, @0], @[@22, @127]];
        if (![bridge.sent isEqualToArray:expected]) {
            NSLog(@"Incorrect mode transition or failure behavior: %@", bridge.sent);
            return 1;
        }
        puts("Verified all 64 mode combinations, all six CCs, the toe switch, mode changes, and MIDI retry behavior.");
    }
    return 0;
}
