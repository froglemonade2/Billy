/**
 * Copyright 2025 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

var gemini = require('./gemini');
var formatting = require('./formatting');
var localHistory = require('./local_history');
var profileTools = require('./profile_tools');
var promptBuilder = require('./prompt');
var usage = require('./usage');
var watchTools = require('./watch_tools');
var uiTools = require('./ui_tools');
var quickCommands = require('./quick_commands');

function CompanionlessRuntime(session) {
    this.session = session;
}

CompanionlessRuntime.prototype.run = function() {
    runCompanionlessModel(this.session);
}

function runCompanionlessModel(session) {
    var threadId = localHistory.ensureThreadId(session);
    var quick = quickCommands.parse(session.prompt);
    if (quick) {
        runQuickCommand(session, threadId, quick);
        return;
    }
    var tools = uiTools.getDeclarations();
    if (profileTools.shouldExpose(session.prompt)) {
        tools = tools.concat(profileTools.getDeclarations());
    }
    var wantsWatchTools = watchTools.shouldExpose(session.prompt);
    if (wantsWatchTools) {
        tools = tools.concat(watchTools.getDeclarations());
    }
    // Timers, alarms, reminders and settings never need a web search, which only slows them down.
    var searchGrounding = !wantsWatchTools;
    var progress = startProgress(session, searchGrounding, tools && tools.length > 0);
    runModelLoop(session, threadId, [{
        type: 'user_input',
        content: [{
            type: 'text',
            text: localHistory.buildInput(threadId, session.prompt)
        }]
    }], 0, progress, searchGrounding, tools);
}

function runModelLoop(session, threadId, history, iteration, progress, searchGrounding, tools) {
    gemini.generate(history, {
        enableSearchGrounding: searchGrounding,
        tools: tools,
        systemInstruction: promptBuilder.buildSystemInstruction()
    }, function(err, response) {
        if (shouldStandDown(session)) {
            progress.done();
            return;
        }
        if (err) {
            progress.done();
            session.handleMessage({data: 'w' + err.message});
            session.handleMessage({data: 'd'});
            session.handleClose({
                code: 1000,
                reason: '',
                wasClean: true
            });
            return;
        }
        if (response.functionCalls && response.functionCalls.length > 0 && iteration < 3) {
            usage.recordGeminiResponse(response);
            appendHistoryItems(history, response.historyItems);
            executeFunctionCalls(session, history, response.functionCalls, function(stoppedForUser, results) {
                if (shouldStandDown(session)) {
                    progress.done();
                    return;
                }
                if (stoppedForUser) {
                    progress.done();
                    return;
                }
                // A timer or alarm that was set needs no second trip to Gemini: confirm it right away.
                var confirmation = confirmationFor(response.functionCalls, results);
                if (confirmation) {
                    localHistory.recordTurn(threadId, session.prompt, confirmation);
                    progress.done();
                    finish(session, confirmation);
                    return;
                }
                progress.update('Writing the answer');
                runModelLoop(session, threadId, history, iteration + 1, progress, searchGrounding, tools);
            });
            return;
        }
        var text = response.text || 'I did not receive a usable answer.';
        usage.recordGeminiResponse(response);
        if (searchGrounding && iteration === 0) {
            usage.recordGroundedSearch();
        }
        localHistory.recordTurn(threadId, session.prompt, text);
        progress.done();
        streamText(session, text);
        session.handleMessage({data: 'd'});
        session.handleClose({
            code: 1000,
            reason: '',
            wasClean: true
        });
    });
}

function startProgress(session, searchGrounding, hasTools) {
    var active = true;
    var timers = [];

    function update(text) {
        if (!active || shouldStandDown(session)) {
            return;
        }
        session.handleMessage({data: 'f' + text});
    }

    if (searchGrounding) {
        update('Searching the web');
        timers.push(setTimeout(function() {
            update('Reading results');
        }, 5000));
        timers.push(setTimeout(function() {
            update('Still working');
        }, 15000));
    } else if (hasTools) {
        update('Understanding the request');
    } else {
        update('Thinking');
        timers.push(setTimeout(function() {
            update('Still thinking');
        }, 5000));
    }

    return {
        update: update,
        done: function() {
            active = false;
            timers.forEach(function(timer) {
                clearTimeout(timer);
            });
            timers = [];
        }
    };
}

function shouldStandDown(session) {
    return !!(session && session.shouldStandDown && session.shouldStandDown());
}

function appendHistoryItems(history, items) {
    if (!items || !Array.isArray(items)) {
        return;
    }
    items.forEach(function(item) {
        history.push(item);
    });
}

function executeFunctionCalls(session, history, calls, callback) {
    var index = 0;
    var results = [];
    function next() {
        if (index >= calls.length) {
            callback(false, results);
            return;
        }
        var call = calls[index++];
        var handledByUi = uiTools.execute(session, call, function(result) {
            if (result && result.stop_for_user) {
                callback(true);
                return;
            }
            history.push({
                type: 'function_result',
                name: call.name,
                call_id: call.id,
                result: [{
                    type: 'text',
                    text: JSON.stringify(result)
                }]
            });
            next();
        });
        if (handledByUi) {
            return;
        }
        var handledByProfile = profileTools.execute(session, call, function(result) {
            history.push({
                type: 'function_result',
                name: call.name,
                call_id: call.id,
                result: [{
                    type: 'text',
                    text: JSON.stringify(result)
                }]
            });
            next();
        });
        if (handledByProfile) {
            return;
        }
        watchTools.execute(session, call, function(result) {
            results[index - 1] = result;
            history.push({
                type: 'function_result',
                name: call.name,
                call_id: call.id,
                result: [{
                    type: 'text',
                    text: JSON.stringify(result)
                }]
            });
            next();
        });
    }
    next();
}

function finish(session, text) {
    streamText(session, text);
    session.handleMessage({data: 'd'});
    session.handleClose({
        code: 1000,
        reason: '',
        wasClean: true
    });
}

function argumentsOf(call) {
    var args = call.arguments || call.args || {};
    if (typeof args === 'string') {
        try {
            return JSON.parse(args);
        } catch (e) {
            return {};
        }
    }
    return args;
}

function describeSet(call) {
    var args = argumentsOf(call);
    var name = args.name ? ' ' + args.name : '';
    if (call.name === 'set_timer') {
        var seconds = (parseInt(args.duration_seconds, 10) || 0) + (parseInt(args.duration_minutes, 10) || 0) * 60 +
            (parseInt(args.duration_hours, 10) || 0) * 3600;
        return (name ? name.trim() + ' timer' : 'Timer') + ' set for ' + quickCommands.describeDuration(seconds) + '.';
    }
    var date = new Date(args.time);
    if (isNaN(date.getTime())) {
        return null;
    }
    return (name ? name.trim() + ' alarm' : 'Alarm') + ' set for ' + quickCommands.describeTime(date) + '.';
}

// Text to show after the model's calls, if they only set timers or alarms and all worked.
function confirmationFor(calls, results) {
    if (!calls || calls.length === 0) {
        return null;
    }
    var lines = [];
    for (var i = 0; i < calls.length; i++) {
        var call = calls[i];
        if ((call.name !== 'set_timer' && call.name !== 'set_alarm') || !results[i] || results[i].status !== 'ok') {
            return null;
        }
        var line = describeSet(call);
        if (!line) {
            return null;
        }
        lines.push(line);
    }
    return lines.join(' ');
}

// Sets a timer or alarm the user asked for in plain words, without asking Gemini.
function runQuickCommand(session, threadId, quick) {
    var call = quick.kind === 'timer' ?
        {name: 'set_timer', arguments: {duration_seconds: quick.seconds, name: quick.name}} :
        {name: 'set_alarm', arguments: {time: quick.time, name: quick.name}};
    console.log('Quick ' + quick.kind + ' without Gemini: ' + JSON.stringify(call.arguments));
    watchTools.execute(session, call, function(result) {
        if (shouldStandDown(session)) {
            return;
        }
        var text;
        if (result && result.status === 'ok') {
            text = describeSet(call);
        } else {
            text = 'I couldn\'t set the ' + quick.kind + ': ' + ((result && result.error) || 'something went wrong.');
        }
        localHistory.recordTurn(threadId, session.prompt, text);
        finish(session, text);
    });
}

function streamText(session, text) {
    text = formatting.forWatch(text).replace(/\u202f/g, '\u00a0');
    var chunk = '';
    for (var i = 0; i < text.length; i++) {
        var next = text[i];
        if (chunk.length > 0 && (chunk + next).length > 80) {
            session.handleMessage({data: 'c' + chunk});
            chunk = '';
        }
        chunk += next;
    }
    if (chunk.length > 0) {
        session.handleMessage({data: 'c' + chunk});
    }
}

exports.CompanionlessRuntime = CompanionlessRuntime;
