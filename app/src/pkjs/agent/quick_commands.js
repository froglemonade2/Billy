/**
 * Recognises simple timer and alarm requests ("set a timer for ten minutes", "pasta timer 8 min",
 * "wake me up at 6:30") so they can be set right away, without a round trip to Gemini.
 * Anything it isn't sure about returns null and goes to Gemini as before.
 */

var NUMBER_WORDS = {
    zero: 0, a: 1, an: 1, one: 1, two: 2, three: 3, four: 4, five: 5, six: 6, seven: 7, eight: 8,
    nine: 9, ten: 10, eleven: 11, twelve: 12, thirteen: 13, fourteen: 14, fifteen: 15, sixteen: 16,
    seventeen: 17, eighteen: 18, nineteen: 19, twenty: 20, thirty: 30, forty: 40, fifty: 50,
    sixty: 60, seventy: 70, eighty: 80, ninety: 90
};

var UNIT_SECONDS = {
    s: 1, sec: 1, secs: 1, second: 1, seconds: 1,
    m: 60, min: 60, mins: 60, minute: 60, minutes: 60,
    h: 3600, hr: 3600, hrs: 3600, hour: 3600, hours: 3600
};

// Words that can surround a timer or alarm request without changing what it means.
var FILLER = ['hey', 'billy', 'please', 'can', 'could', 'would', 'will', 'you', 'i', 'want', 'need',
    'set', 'start', 'make', 'create', 'put', 'add', 'give', 'me', 'my', 'up', 'a', 'an', 'the', 'new',
    'timer', 'countdown', 'count', 'down', 'for', 'on', 'of', 'and', 'just', 'quick', 'ok',
    'okay', 'go', 'run', 'it'];

function isFiller(word) {
    return FILLER.indexOf(word) !== -1;
}

function tokenize(prompt) {
    return String(prompt || '')
        .toLowerCase()
        .replace(/[\u2019']/g, '')
        .replace(/(\d)([a-z])/g, '$1 $2')
        .replace(/-/g, ' ')
        .replace(/[^a-z0-9:. ]/g, ' ')
        .replace(/\.(\s|$)/g, ' ')
        .split(/\s+/)
        .filter(function(word) { return word.length > 0; });
}

// Reads a number at tokens[i]: "5", "2.5", "twenty five", "a". Returns {value, next} or null.
function readNumber(tokens, i) {
    var word = tokens[i];
    if (word === undefined) {
        return null;
    }
    if (/^\d+(\.\d+)?$/.test(word)) {
        return {value: parseFloat(word), next: i + 1};
    }
    if (!(word in NUMBER_WORDS)) {
        return null;
    }
    var value = NUMBER_WORDS[word];
    var next = i + 1;
    if (value >= 20 && value % 10 === 0 && tokens[next] in NUMBER_WORDS && NUMBER_WORDS[tokens[next]] < 10 &&
            NUMBER_WORDS[tokens[next]] > 0 && tokens[next] !== 'a' && tokens[next] !== 'an') {
        value += NUMBER_WORDS[tokens[next]];
        next += 1;
    }
    return {value: value, next: next};
}

// Finds durations ("10 minutes", "an hour and a half", "half an hour") and marks their tokens.
function readDuration(tokens, used) {
    var total = 0;
    var found = false;
    for (var i = 0; i < tokens.length; i++) {
        if (used[i]) {
            continue;
        }
        if (tokens[i] === 'half' && (tokens[i + 1] === 'an' || tokens[i + 1] === 'a') && UNIT_SECONDS[tokens[i + 2]] >= 60) {
            total += UNIT_SECONDS[tokens[i + 2]] / 2;
            used[i] = used[i + 1] = used[i + 2] = true;
            found = true;
            i += 2;
            continue;
        }
        var number = readNumber(tokens, i);
        if (!number) {
            continue;
        }
        var value = number.value;
        var unitIndex = number.next;
        // "one and a half hours"
        if (tokens[unitIndex] === 'and' && tokens[unitIndex + 1] === 'a' && tokens[unitIndex + 2] === 'half' &&
                tokens[unitIndex + 3] in UNIT_SECONDS) {
            value += 0.5;
            unitIndex += 3;
        }
        if (!(tokens[unitIndex] in UNIT_SECONDS)) {
            continue;
        }
        var unit = UNIT_SECONDS[tokens[unitIndex]];
        var end = unitIndex + 1;
        // "an hour and a half"
        if (tokens[end] === 'and' && tokens[end + 1] === 'a' && tokens[end + 2] === 'half') {
            value += 0.5;
            end += 3;
        }
        for (var j = i; j < end; j++) {
            used[j] = true;
        }
        total += value * unit;
        found = true;
        i = end - 1;
    }
    return found ? Math.round(total) : 0;
}

function titleCase(words) {
    return words.map(function(word) {
        return word.charAt(0).toUpperCase() + word.slice(1);
    }).join(' ');
}

// Picks out a timer's name ("for pasta", "called tea", "pasta timer") from the unused tokens.
// Returns {name} or null if some words are left that we don't understand.
function readName(tokens, used) {
    var name = [];
    var named = tokens.indexOf('called') !== -1 ? tokens.indexOf('called') : tokens.indexOf('named');
    if (named !== -1) {
        used[named] = true;
        for (var k = named + 1; k < tokens.length; k++) {
            if (!used[k]) {
                name.push(tokens[k]);
                used[k] = true;
            }
        }
    }
    for (var i = 0; i < tokens.length; i++) {
        if (used[i] || isFiller(tokens[i])) {
            continue;
        }
        // "set a timer to 5 minutes" is fine, but "add 5 minutes to my timer" is about another timer.
        if (tokens[i] === 'to' && used[i + 1]) {
            used[i] = true;
            continue;
        }
        // Only "for <name>" at the end, or "<name> timer", may carry a name.
        var afterFor = false;
        for (var b = i - 1; b >= 0; b--) {
            if (tokens[b] === 'for') {
                afterFor = true;
                break;
            }
            if (!used[b] && !isFiller(tokens[b])) {
                continue;
            }
            if (used[b]) {
                break;
            }
        }
        var beforeTimer = false;
        for (var f = i + 1; f < tokens.length; f++) {
            if (tokens[f] === 'timer' || tokens[f] === 'countdown') {
                beforeTimer = true;
                break;
            }
            if (used[f] || isFiller(tokens[f])) {
                break;
            }
        }
        if (!afterFor && !beforeTimer) {
            return null;
        }
        name.push(tokens[i]);
        used[i] = true;
    }
    if (name.length > 3) {
        return null;
    }
    return {name: name.length > 0 ? titleCase(name) : null};
}

function hasAny(tokens, words) {
    for (var i = 0; i < words.length; i++) {
        if (tokens.indexOf(words[i]) !== -1) {
            return true;
        }
    }
    return false;
}

var NOT_A_SIMPLE_REQUEST = ['add', 'another', 'extra', 'longer', 'shorter', 'existing', 'current', 'remind', 'reminder', 'reminders', 'cancel', 'delete', 'remove', 'stop', 'clear',
    'how', 'what', 'when', 'which', 'why', 'where', 'who', 'is', 'are', 'list', 'show', 'check', 'every',
    'daily', 'tomorrow', 'monday', 'tuesday', 'wednesday', 'thursday', 'friday', 'saturday', 'sunday',
    'not', 'dont', 'snooze', 'stopwatch', 'left', 'remaining', 'change', 'extend', 'more', 'less'];

function parseTimer(tokens) {
    if (hasAny(tokens, NOT_A_SIMPLE_REQUEST) || hasAny(tokens, ['alarm', 'alarms', 'wake', 'at'])) {
        return null;
    }
    var used = tokens.map(function() { return false; });
    var seconds = readDuration(tokens, used);
    if (seconds < 1 || seconds > 24 * 3600) {
        return null;
    }
    var named = readName(tokens, used);
    if (!named) {
        return null;
    }
    return {kind: 'timer', seconds: seconds, name: named.name};
}

function pad2(n) {
    return (n < 10 ? '0' : '') + n;
}

function isoWithOffset(date) {
    var offset = -date.getTimezoneOffset();
    var sign = offset >= 0 ? '+' : '-';
    offset = Math.abs(offset);
    return date.getFullYear() + '-' + pad2(date.getMonth() + 1) + '-' + pad2(date.getDate()) + 'T' +
        pad2(date.getHours()) + ':' + pad2(date.getMinutes()) + ':00' + sign + pad2(Math.floor(offset / 60)) + ':' + pad2(offset % 60);
}

// The next time the clock shows hour:minute. Without am/pm, an hour from 1 to 12 can mean either half of the day.
function nextOccurrence(now, hour, minute, ampmGiven) {
    var candidates = [hour];
    if (!ampmGiven && hour >= 1 && hour <= 12) {
        candidates = [hour % 12, hour % 12 + 12];
    }
    var best = null;
    candidates.forEach(function(h) {
        var date = new Date(now.getTime());
        date.setHours(h, minute, 0, 0);
        if (date.getTime() <= now.getTime()) {
            date.setDate(date.getDate() + 1);
        }
        if (!best || date.getTime() < best.getTime()) {
            best = date;
        }
    });
    return best;
}

function parseAlarm(tokens, now) {
    var isAlarm = tokens.indexOf('alarm') !== -1 || (tokens.indexOf('wake') !== -1 && tokens.indexOf('me') !== -1);
    if (!isAlarm || hasAny(tokens, NOT_A_SIMPLE_REQUEST)) {
        return null;
    }
    var used = tokens.map(function() { return false; });
    var date = null;
    var inIndex = tokens.indexOf('in');
    var atIndex = tokens.indexOf('at') !== -1 ? tokens.indexOf('at') : tokens.indexOf('for');
    if (inIndex !== -1) {
        used[inIndex] = true;
        var seconds = readDuration(tokens, used);
        if (seconds < 60) {
            return null;
        }
        date = new Date(now.getTime() + seconds * 1000);
    } else if (atIndex !== -1) {
        used[atIndex] = true;
        var i = atIndex + 1;
        var hour, minute = 0;
        var m = /^(\d{1,2})(?::|\.)(\d{2})$/.exec(tokens[i] || '');
        if (m) {
            hour = parseInt(m[1], 10);
            minute = parseInt(m[2], 10);
            used[i] = true;
            i += 1;
        } else {
            var number = readNumber(tokens, i);
            if (!number || tokens[i] === 'a' || tokens[i] === 'an' || number.value !== Math.floor(number.value)) {
                return null;
            }
            hour = number.value;
            for (var u = i; u < number.next; u++) {
                used[u] = true;
            }
            i = number.next;
            if (tokens[i] === 'oclock') {
                used[i] = true;
                i += 1;
            } else {
                var minutes = readNumber(tokens, i);
                if (minutes && tokens[i] !== 'a' && tokens[i] !== 'an' && minutes.value < 60) {
                    minute = minutes.value;
                    for (var v = i; v < minutes.next; v++) {
                        used[v] = true;
                    }
                    i = minutes.next;
                }
            }
        }
        var ampm = null;
        if (tokens[i] === 'am' || tokens[i] === 'a.m' || tokens[i] === 'a.m.') {
            ampm = 'am';
        } else if (tokens[i] === 'pm' || tokens[i] === 'p.m' || tokens[i] === 'p.m.') {
            ampm = 'pm';
        }
        if (ampm) {
            used[i] = true;
            if (hour < 1 || hour > 12) {
                return null;
            }
            hour = hour % 12 + (ampm === 'pm' ? 12 : 0);
        }
        if (hour > 23 || minute > 59) {
            return null;
        }
        date = nextOccurrence(now, hour, minute, !!ampm || hour > 12 || hour === 0);
    } else {
        return null;
    }
    tokens.forEach(function(word, index) {
        if (word === 'alarm' || word === 'wake') {
            used[index] = true;
        }
    });
    var named = readName(tokens, used);
    if (!named) {
        return null;
    }
    return {kind: 'alarm', time: isoWithOffset(date), date: date, name: named.name};
}

exports.parse = function(prompt, now) {
    now = now || new Date();
    var tokens = tokenize(prompt);
    if (tokens.length === 0 || tokens.length > 14) {
        return null;
    }
    return parseAlarm(tokens, now) || parseTimer(tokens);
};

function plural(n, word) {
    return n + ' ' + word + (n === 1 ? '' : 's');
}

exports.describeDuration = function(seconds) {
    var parts = [];
    var h = Math.floor(seconds / 3600);
    var m = Math.floor((seconds % 3600) / 60);
    var s = seconds % 60;
    if (h) parts.push(plural(h, 'hour'));
    if (m) parts.push(plural(m, 'minute'));
    if (s) parts.push(plural(s, 'second'));
    return parts.join(' ');
};

exports.describeTime = function(date) {
    return pad2(date.getHours()) + ':' + pad2(date.getMinutes());
};
