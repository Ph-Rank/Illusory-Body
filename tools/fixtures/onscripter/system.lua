local count = 0

function NSCOM_fixtureevent()
    local target = NSPopInt()
    NSPopComma()
    local x = NSPopInt()
    NSPopComma()
    local y = NSPopInt()

    count = count + 1
    local file = assert(io.open("events.jsonl", "a"))
    local event = count == 1 and "ready" or "target"
    file:write(string.format('{"event":"%s","sequence":%d,"target":%d,"x":%d,"y":%d}\n',
        event, count, target, x, y))
    file:close()
end
