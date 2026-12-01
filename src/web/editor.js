"use strict";

const byId = id => document.getElementById(id);
const element = (tag, text, className) => {
	const node = document.createElement(tag);
	if (text !== undefined) node.textContent = text;
	if (className) node.className = className;
	return node;
};
const button = (label, fn, name) => {
	const node = element("button", label);
	node.type = "button";
	if (name) node.setAttribute("aria-label", name);
	node.addEventListener("click", fn);
	return node;
};
const identifierPattern = "[A-Za-z_][A-Za-z0-9_\\-]*";
const primitiveTypes = ["bool", "i64", "u64", "f64", "text", "octets", "bits"];
const moduleTypes = new Map();
const literalTypes = () => [...primitiveTypes, "tuple", ...[...moduleTypes]
	.filter(([, form]) => form !== "none").map(([name]) => name)];
const integerBounds = {
	i64: [-(1n << 63n), (1n << 63n) - 1n],
	u64: [0n, (1n << 64n) - 1n],
};
const decimalInteger = /^-?\d+$/;
const numericType = type => type === "f64" || Object.hasOwn(integerBounds, type);
const groups = {core: "Logic", array: "Arrays", file: "Files", udp: "UDP",
	multicast: "Multicast", tak: "TAK", cot: "CoT", xml: "XML", json: "JSON",
	vmf: "VMF", "vmf.field": "VMF Fields", call: "Pipelines", record: "Records"};
const actions = new Map();
const cards = new Map();
const parameterAnchors = new Map();
const resultAnchors = new Map();
let flow;
let selected;
let view = {kind: "entry"};
let panelMode = "card";
let dirty = false;
let lastStatus;
const drafts = new Map();
const clauseIds = new WeakMap();
let nextClauseId = 0;
const empty = () => ({format: "stream-pipeline/2", entry: {name: "main", nodes: []},
	records: {}, pipelines: {}});
const parse = text => JSON.parse(text, (_, value, context) =>
	typeof value === "number" && !Number.isSafeInteger(value) &&
	context && decimalInteger.test(context.source) ? JSON.rawJSON(context.source) : value);
const pretty = value => JSON.stringify(value, null, 2);
const concrete = (type, card) => type.startsWith("$type") ?
	(card?.settings?.type || "?") + type.slice(5) : type;
const v2 = () => flow.format === "stream-pipeline/2";
const owns = (map, name) => map && Object.hasOwn(map, name) ? map[name] : undefined;
const records = () => flow.records || {};
const pipelines = () => flow.pipelines || {};
const recordName = type => /^record<([^>]+)>$/.exec(type || "")?.[1];
const members = type => owns(records(), recordName(type));
const pipelineHere = () => view.kind === "pipeline" ? owns(pipelines(), view.name) : undefined;
const clauseHere = () => pipelineHere()?.clauses[view.clause];
const graph = () => !v2() ? flow : view.kind === "entry" ? flow.entry :
	view.kind === "pipeline" ? clauseHere() : undefined;
const nodes = () => graph()?.nodes || [];
const cardById = id => nodes().find(node => node.id === id);
function draftPrefix() {
	const clause = clauseHere();
	if (clause && !clauseIds.has(clause)) clauseIds.set(clause, ++nextClauseId);
	return JSON.stringify([view.kind, view.name, clause && clauseIds.get(clause)]) + "/";
}
const draftKey = key => draftPrefix() + key;
const cardAction = card => card.call ? `Call ${card.call}` : card.action;
const acceptsAbsence = spec => spec.mode === "optional" || spec.mode === "outcome";
const portDefinitions = map => Object.entries(map || {}).map(([name, spec]) => ({
	name, type: spec.type, optional: spec.optional || acceptsAbsence(spec),
}));
const outputPort = spec => ({name: "value", type: spec?.type || "?", optional: spec?.optional});

function cardDefinition(card) {
	if (card.call) {
		const definition = owns(pipelines(), card.call);
		return definition && {label: cardAction(card), settings: [],
			inputs: portDefinitions(definition.inputs), outputs: [outputPort(definition.result)]};
	}
	if (v2() && (card.action === "record.make" || card.action === "record.get")) {
		const type = card.settings?.type || "?";
		const fields = members(type);
		const make = card.action === "record.make";
		return {
			label: make ? "Make Record" : "Select Field",
			settings: [{name: "type"}, ...(make ? [] : [{name: "field"}])],
			inputs: make ? portDefinitions(fields) : [{name: "record", type}],
			outputs: [outputPort(make ? {type} : owns(fields, card.settings?.field))],
		};
	}
	return actions.get(card.action);
}
const customName = card => typeof card?.label === "string" ? card.label : "";
const cardReference = (id, label) => label ? `${label} (${id})` : id;
const groupOf = name => name.split(".")[0];

function notice(text, error = false) {
	byId("notice").textContent = text;
	byId("notice").dataset.error = error;
}

function edit() {
	if (!dirty) notice("Unsaved changes");
	dirty = true;
}

async function api(path, method = "GET", data) {
	const options = method === "POST" ?
		{method, headers: {"Content-Type": "application/json"}, body: data ?? "{}"} : {};
	const response = await fetch("/api/" + path, options);
	const result = parse(await response.text());
	if (!response.ok) throw Error(result.message || "Request failed");
	return result;
}

function runClick(id, operation) {
	byId(id).addEventListener("click", async () => {
		try { await operation(); }
		catch (error) { notice(error.message, true); }
	});
}

function refreshPalette() {
	const search = byId("filter").value.toLowerCase();
	const sections = new Map();
	const palette = byId("palette");
	palette.replaceChildren();
	if (view.kind === "record" || !graph()) return;
	const available = [...actions.values()].filter(action =>
		action.name !== "vmf.field" && (view.kind !== "pipeline" || action.callable));
	if (v2()) {
		if (Object.keys(records()).length) {
			for (const name of ["record.make", "record.get"])
				available.push({name, label: cardDefinition({action: name}).label});
		}
		for (const name of Object.keys(pipelines()))
			if (view.kind !== "pipeline" || view.name !== name)
				available.push({name: "call." + name, label: "Call " + name, call: name});
	}
	for (const action of available) {
		const group = action.name.startsWith("vmf.field.") ? "vmf.field" : groupOf(action.name);
		const heading = groups[group] || group;
		if (!(`${action.label} ${action.name} ${heading}`.toLowerCase().includes(search))) continue;
		if (!sections.has(group)) {
			const section = element("section");
			section.append(element("h3", heading));
			sections.set(group, section);
			palette.append(section);
		}
		sections.get(group).append(button(action.label, () => addCard(action)));
	}
}

function addCard(action) {
	const name = action.call ? "call" : action.name.split(".").pop();
	let n = 1;
	while (nodes().some(card => card.id === `${name}-${n}`)) ++n;
	const card = action.call ? {id: `${name}-${n}`, call: action.call, inputs: {}} :
		{id: `${name}-${n}`, action: action.name, settings: {}, inputs: {}};
	if (action.name === "vmf.layout") Object.assign(card.settings,
		{message_standard: "MIL-STD-6017B", elements: []});
	if (groupOf(action.name) === "record")
		card.settings.type = `record<${Object.keys(records())[0]}>`;
	nodes().push(card);
	panelMode = "card";
	selected = card.id;
	edit();
	render();
}

function cardDepth(card, memo, visited) {
	if (memo.has(card.id)) return memo.get(card.id);
	if (visited.has(card.id)) return 0;
	visited.add(card.id);
	let depth = 0;
	for (const binding of Object.values(card.inputs || {})) {
		const source = cardById(binding?.node);
		if (source) depth = Math.max(depth, cardDepth(source, memo, visited) + 1);
	}
	visited.delete(card.id);
	memo.set(card.id, depth);
	return depth;
}

function ports(card) {
	const output = [];
	for (const port of cardDefinition(card)?.inputs || []) {
		if (!port.indexed) {
			output.push(port);
		} else {
			const names = Object.keys(card.inputs || {}).filter(name => name.startsWith(port.name + "."));
			names.sort((a, b) => Number(a.split(".").pop()) - Number(b.split(".").pop()));
			for (const name of names) output.push({...port, name, family: port.name});
		}
	}
	return output;
}

function bindingLabel(name, type, binding) {
	if (binding?.node) {
		const source = customName(cardById(binding.node)) || binding.node;
		return `${name} ← ${source}.${binding.output}`;
	}
	if (binding?.var) return `${name} ← ${binding.var}`;
	if (binding?.absent) return `${name} · absent`;
	return `${name} · ${type}`;
}

function terminalPorts() {
	const clause = clauseHere();
	if (!clause) return [];
	if (!clause.tailcall)
		return [["value", pipelineHere().result.type, clause.return]];
	const target = owns(pipelines(), clause.tailcall.pipeline);
	return Object.entries(target?.inputs || {}).map(([name, spec]) =>
		[name, spec.type, owns(clause.tailcall.inputs, name)]);
}

function scopeColumn(container, tile) {
	const column = element("div", undefined, "column");
	column.append(tile);
	container.append(column);
}

function scopeCards(container, result) {
	const clause = clauseHere();
	if (!clause) return;
	if (result) {
		const title = clause.tailcall ? `Tail call ${clause.tailcall.pipeline}` : "Return";
		const terminal = button(title, () => {
			selected = undefined;
			panelMode = "clause";
			render();
		}, "Configure clause result");
		terminal.className = "card terminal";
		terminal.dataset.selected = !selected && panelMode === "clause";
		for (const [name, type, binding] of terminalPorts()) {
			const port = element("span", bindingLabel(name, type, binding), binding ? "port bound" : "port");
			resultAnchors.set(name, port);
			terminal.append(port);
		}
		scopeColumn(container, terminal);
	} else {
		const inputs = variables();
		if (!inputs.size) return;
		const parameters = element("div", undefined, "card parameters");
		parameters.append(element("b", "Parameters and bindings"));
		for (const [name, spec] of inputs) {
			const port = element("span", `${name} · ${spec.type} ∘`, "port output");
			parameterAnchors.set(name, port);
			parameters.append(port);
		}
		scopeColumn(container, parameters);
	}
}

function board() {
	const container = byId("cards");
	container.replaceChildren();
	cards.clear();
	parameterAnchors.clear();
	resultAnchors.clear();
	byId("count").textContent = graph() ? `${nodes().length} cards` : "";
	if (!graph()) return;
	if (!nodes().length && !clauseHere()) container.append(element("p", "Add an action to begin."));
	scopeCards(container, false);
	const columns = new Map();
	const memo = new Map();
	for (const card of nodes()) {
		const depth = cardDepth(card, memo, new Set());
		if (!columns.has(depth)) columns.set(depth, element("div", undefined, "column"));
		const def = cardDefinition(card);
		const tile = button("", () => { selected = card.id; panelMode = "card"; render(); },
			`Configure ${card.id}`);
		tile.className = "card";
		tile.dataset.selected = card.id === selected;
		tile.dataset.group = card.call ? "call" : groupOf(card.action);
		tile.dataset.source = Boolean(def?.source);
		const name = customName(card);
		if (name) tile.setAttribute("aria-description", name);
		tile.append(element("b", name || def?.label || cardAction(card)), element("small", card.id));
		const anchors = {input: new Map(), output: new Map()};
		const known = new Set();
		for (const port of ports(card)) {
			const binding = owns(card.inputs, port.name);
			const label = bindingLabel(port.name, concrete(port.type, card), binding);
			const point = element("span", label, "port");
			point.dataset.input = port.name;
			if (binding?.node) point.title = `${binding.node}.${binding.output}`;
			if (binding) point.classList.add("bound");
			anchors.input.set(port.name, point); known.add(port.name);
			tile.append(point);
		}
		for (const name of Object.keys(card.inputs || {})) {
			if (known.has(name)) continue;
			const point = element("span", name, "port error");
			anchors.input.set(name, point);
			tile.append(point);
		}
		for (const port of def?.outputs || []) {
			const point = element("span", `${port.name} · ${concrete(port.type, card)} ∘`, "port output");
			anchors.output.set(port.name, point);
			tile.append(point);
		}
		cards.set(card.id, anchors);
		columns.get(depth).append(tile);
	}
	for (const depth of [...columns.keys()].sort((a, b) => a - b)) container.append(columns.get(depth));
	scopeCards(container, true);
	requestAnimationFrame(wires);
}

function wires() {
	const canvas = byId("wires");
	const board = byId("board");
	const bounds = board.getBoundingClientRect();
	const scale = window.devicePixelRatio || 1;
	canvas.width = Math.ceil(board.clientWidth * scale);
	canvas.height = Math.ceil(board.clientHeight * scale);
	canvas.style.transform = `translate(${board.scrollLeft}px, ${board.scrollTop}px)`;
	canvas.style.width = `${canvas.width / scale}px`;
	canvas.style.height = `${canvas.height / scale}px`;
	const context = canvas.getContext("2d");
	if (!context) return;
	context.scale(scale, scale);
	context.lineWidth = 1.6;
	context.strokeStyle = "#66c6ad";
	const link = (binding, to) => {
		const from = binding?.var ? parameterAnchors.get(binding.var) :
			cards.get(binding?.node)?.output.get(binding.output);
		if (!from || !to) return;
		const start = from.getBoundingClientRect();
		const end = to.getBoundingClientRect();
		const x1 = start.right - bounds.left + 5;
		const y1 = (start.top + start.bottom) / 2 - bounds.top;
		const x2 = end.left - bounds.left - 4;
		const y2 = (end.top + end.bottom) / 2 - bounds.top;
		const distance = Math.max(20, Math.abs(x2 - x1) * .38);
		context.beginPath();
		context.moveTo(x1, y1);
		context.bezierCurveTo(x1 + distance, y1, x2 - distance, y2, x2, y2);
		context.stroke();
	};
	for (const card of nodes()) {
		for (const [name, binding] of Object.entries(card.inputs || {}))
			link(binding, cards.get(card.id)?.input.get(name));
	}
	for (const [name, , binding] of terminalPorts()) link(binding, resultAnchors.get(name));
}

function labeled(container, title, control) {
	const label = element("label", title);
	control.setAttribute("aria-label", title);
	label.append(control);
	container.append(label);
	return control;
}

function picker(parent, title, values, value, choose) {
	const select = element("select");
	for (const [key, name] of values) {
		const option = element("option", name);
		option.value = key;
		select.append(option);
	}
	select.value = value;
	select.addEventListener("change", () => choose(select.value));
	return labeled(parent, title, select);
}

function readNumber(type, text) {
	if (type === "f64" && !Number.isFinite(Number(text))) throw Error("Expected a finite number");
	if (!decimalInteger.test(text)) {
		if (type === "f64") return Number(text);
		throw Error("Expected a whole number");
	}
	const integer = BigInt(text);
	const bounds = integerBounds[type];
	if (bounds && (integer < bounds[0] || integer > bounds[1]))
		throw Error("Number outside the supported range");
	return parse(String(integer));
}

function occurrenceInput(parent, title, key, value, change) {
	const group = element("fieldset", undefined, "number-array");
	group.append(element("legend", title));
	const items = Array.isArray(value) ? value.slice() : [];
	const redraw = () => { change(items.slice()); edit(); render(); };
	items.forEach((item, index) => {
		const row = element("div", undefined, "number-array-item");
		const label = `${title} item ${index + 1}`;
		field(row, label, `${key}.${index}`, "u64", item, next => {
			items[index] = next;
			change(items.slice());
		}, true);
		row.append(button("Remove", () => {
			for (let i = index; i < items.length; ++i) {
				const next = drafts.get(`${key}.${i + 1}`);
				if (next === undefined) drafts.delete(`${key}.${i}`);
				else drafts.set(`${key}.${i}`, next);
			}
			items.splice(index, 1);
			redraw();
		}, `Remove ${label}`));
		group.append(row);
	});
	group.append(button("Add item", () => { items.push(0); redraw(); }, `Add ${title} item`));
	parent.append(group);
	return group;
}

function field(parent, title, key, type, value, change, required = false) {
	const form = moduleTypes.get(type);
	const isText = type === "text" || form === "text";
	const isNumber = numericType(type);
	const multiline = form === "json" || type === "bits" || type === "tuple" ||
		type.endsWith("[]");
	const input = element(multiline ? "textarea" : "input");
	const bounds = isNumber && integerBounds[type];
	const updateStepping = () => {
		// Native stepping uses floats. Preserve exact large integers during edits.
		if (bounds) input.toggleAttribute("data-exact-integer",
			Math.abs(Number(input.value)) >= Number.MAX_SAFE_INTEGER);
	};
	if (isNumber) {
		input.type = "number";
		input.inputMode = type === "u64" ? "numeric" : "decimal";
		input.step = bounds ? "1" : "any";
		input.required = required;
		if (bounds) {
			input.min = String(bounds[0]);
			input.max = String(bounds[1]);
			input.addEventListener("keydown", event => {
				if (!input.hasAttribute("data-exact-integer") ||
					(event.key !== "ArrowUp" && event.key !== "ArrowDown")) return;
				event.preventDefault();
				if (!decimalInteger.test(input.value)) return;
				const next = BigInt(input.value) + (event.key === "ArrowUp" ? 1n : -1n);
				if (next < bounds[0] || next > bounds[1]) return;
				input.value = String(next);
				input.dispatchEvent(new Event("input"));
			});
		}
	}
	input.value = drafts.get(key) ?? (value === undefined ? "" :
		isText || type === "octets" ? value : pretty(value));
	updateStepping();
	if (drafts.has(key)) input.setAttribute("aria-invalid", "true");
	input.addEventListener("input", () => {
		edit();
		updateStepping();
		try {
			const text = input.value;
			if (isNumber && (input.validity.badInput || (required && !text)))
				throw Error("Expected a number");
			const val = !text && !isText ? undefined :
				isNumber ? readNumber(type, text) :
				isText || type === "octets" ? text : parse(text);
			change(val);
			drafts.delete(key);
			input.removeAttribute("aria-invalid");
		} catch {
			drafts.set(key, input.value);
			input.setAttribute("aria-invalid", "true");
		}
	});
	return labeled(parent, title, input);
}

function setEntry(target, key, value) {
	if (value === undefined) delete target[key];
	else Object.defineProperty(target, key, {value, enumerable: true, configurable: true, writable: true});
}

function addSetting(form, card, setting) {
	const key = setting.name;
	const value = card.settings[key];
	if (key === "field" && card.action === "record.get") {
		const keys = Object.keys(members(card.settings.type) || {});
		picker(form, key, [["", "Choose a field"], ...keys.map(name => [name, name])],
			value || "", next => { setEntry(card.settings, key, next || undefined); edit(); render(); });
		return;
	}
	if (key === "type") {
		const recordOnly = card.action === "record.make" || card.action === "record.get";
		const types = recordOnly ? Object.keys(records()).map(name => `record<${name}>`) :
			typeChoices(value);

		picker(form, key, [["", "Choose a type"], ...types.map(type => [type, type])], value || "",
			next => {
				setEntry(card.settings, key, next || undefined);
				if (card.action === "record.get") delete card.settings.field;
				edit(); render();
			});
		return;
	}
	if (key === "protocol" || key === "profile") {
		const choices = key === "protocol" ? ["xml-only", "protobuf-only", "negotiated"] : ["C", "D"];
		picker(form, key, [["", "Choose"], ...choices.map(type => [type, type])], value || "",
			next => { setEntry(card.settings, key, next || undefined); edit(); });
		return;
	}
	const draft = draftKey(card.id + ".settings." + key);
	const change = next => setEntry(card.settings, key, next);
	if (key === "occurrence" && setting.type === "u64[]") {
		occurrenceInput(form, key, draft, value, change);
		return;
	}
	const input = field(form, key, draft, setting.type, value, change);
	if (card.action === "multicast.receive" && key === "interface")
		input.placeholder = "Automatic, IPv4 address, or name";
}

function defaultLiteral(type) {
	if (type.endsWith("[]") || type === "tuple") return [];
	if (type === "i64" || type === "u64" || type === "f64") return 0;
	if (type === "bool") return false;
	if (type === "bits") return {hex: "", count: 0};
	if (moduleTypes.get(type) === "json") return null;
	return "";
}

function bindingRow(container, port, binding, change, card) {
	const row = element("div", undefined, "input-row");
	const type = concrete(port.type, card);
	const key = draftKey(card ? card.id + ".inputs." + port.name : "clause." + port.name);
	row.append(element("h4", `${port.name} · ${type}${port.optional ? " · optional" : ""}`));
	const candidates = new Map(port.family ? [] : [["", ["Unbound", undefined]]]);
	if (port.allowAbsent) candidates.set("absent", ["Absent", {absent: true}]);
	if (type === "any" || type === "?" || literalTypes().includes(type.replace(/(\[\])+$/, "")))
		candidates.set("literal", ["Typed literal", {type: type === "any" || type === "?" ? "text" : type}]);
	for (const source of nodes()) {
		const def = cardDefinition(source);
		if (source === card || (card && cardDefinition(card)?.startup && !def?.startup)) continue;
		for (const output of def?.outputs || []) {
			const actual = concrete(output.type, source);
			if (type !== "any" && type !== actual) continue;
			const value = {node: source.id, output: output.name};
			const name = cardReference(source.id, customName(source));
			candidates.set(JSON.stringify(value), [`${name} → ${output.name} (${actual})`, value]);
		}
	}
	if (!card || !cardDefinition(card)?.startup) {
		for (const [name, variable] of variables()) {
			if (type !== "any" && type !== variable.type) continue;
			const value = {var: name};
			candidates.set(JSON.stringify(value), [`Parameter ${name} (${variable.type})`, value]);
		}
	}
	let choice = "";
	if (binding?.var) choice = JSON.stringify({var: binding.var});
	else if (binding?.node) choice = JSON.stringify({node: binding.node, output: binding.output});
	else if (binding?.absent) choice = "absent";
	else if (typeof binding?.type === "string") choice = "literal";
	if (choice && !candidates.has(choice))
		candidates.set(choice, ["Incompatible binding", binding]);
	picker(row, `${port.name} binding`, [...candidates].map(([key, [label]]) => [key, label]),
		choice, next => {
			const value = candidates.get(next)[1];
			change(next === "literal" ? {type: value.type, value: defaultLiteral(value.type)} : value);
			drafts.delete(key);
			edit();
			render();
		});
	if (choice === "literal" && typeof binding?.type === "string") {
		if (type === "any") {
			const names = literalTypes();
			const types = [...new Set([...names, ...names.map(type => type + "[]"), binding.type])];
			picker(row, `${port.name} literal type`, types.map(type => [type, type]), binding.type,
				next => {
					binding.type = next; binding.value = defaultLiteral(next);
					drafts.delete(key);
					edit(); render();
				});
		}
		field(row, `${port.name} literal`, key,
			binding.type, binding.value, next => setEntry(binding, "value", next));
	}
	container.append(row);
	return row;
}

function bindRow(container, card, port) {
	const row = bindingRow(container, port, owns(card.inputs, port.name),
		value => setEntry(card.inputs, port.name, value), card);
	if (port.family) row.append(button("Remove input", () => {
		const current = ports(card).filter(item => item.family === port.family);
		const remaining = current.filter(item => item.name !== port.name).map(item => card.inputs[item.name]);
		for (const item of current) {
			delete card.inputs[item.name];
			drafts.delete(draftKey(card.id + ".inputs." + item.name));
		}
		remaining.forEach((value, index) => { card.inputs[`${port.family}.${index}`] = value; });
		edit(); render();
	}, `Remove ${port.name}`));
}

function layoutFields(parent, card, values, prefix) {
	const add = element("div", undefined, "layout-tools");
	add.append(button("Add field", () => {
		values.push({key: "", number_of_bits: 8}); edit(); render();
	}), button("Add group", () => {
		values.push([{key: "", number_of_bits: 8}]); edit(); render();
	}));
	parent.append(add);
	values.forEach((value, index) => {
		const row = element("div", undefined, "element");
		const head = element("div", undefined, "element-head");
		const id = `${prefix}.${index}`;
		const clearDrafts = () => {
			for (const draft of drafts.keys())
				if (draft.startsWith(prefix + ".")) drafts.delete(draft);
		};
		const wrap = next => { clearDrafts(); values[index] = next; edit(); render(); };
		const move = offset => {
			const other = index + offset;
			clearDrafts();
			[values[index], values[other]] = [values[other], values[index]];
			edit(); render();
		};
		head.append(element("span", `Element ${index + 1}`));
		if (index) head.append(button("↑", () => move(-1), "Move element up"));
		if (index < values.length - 1) head.append(button("↓", () => move(1), "Move element down"));
		head.append(button("Remove", () => { clearDrafts(); values.splice(index, 1); edit(); render(); }, "Remove element"));
		row.append(head);
		const options = element("div", undefined, "layout-tools");
		options.append(button("Wrap optional", () => wrap({optional: value})),
			button("Wrap fixed repeat", () => wrap({repeat: {count: 1, body: value}})),
			button("Wrap counted repeat", () => wrap({repeat: {count_from: "", maximum: 1, body: value}})));
		row.append(options);
		layoutElement(row, card, value, id, wrap);
		parent.append(row);
	});
}

function layoutElement(parent, card, value, path, replace) {
	const body = element("div", undefined, "element-body");
	parent.append(body);
	if (Array.isArray(value)) {
		body.append(element("h4", "Group"));
		layoutFields(body, card, value, path + ".group");
		return;
	}
	if (!value || typeof value !== "object") {
		field(body, "Element JSON", path, "json", value, replace);
		return;
	}
	if (Object.hasOwn(value, "optional")) {
		body.append(element("h4", "Optional"),
			button("Unwrap optional", () => replace(value.optional)));
		layoutElement(body, card, value.optional, path + ".optional",
			next => { value.optional = next; edit(); render(); });
		return;
	}
	if (value.repeat && typeof value.repeat === "object") {
		const repeat = value.repeat;
		body.append(element("h4", "Repeat"), button("Unwrap repeat", () => replace(repeat.body)));
		const fixed = Object.hasOwn(repeat, "count");
		for (const key of fixed ? ["count"] : ["count_from", "maximum", "minimum", "bias"]) {
			field(body, key, path + ".repeat." + key,
				key === "count_from" ? "text" : key === "bias" ? "i64" : "u64",
				repeat[key], next => setEntry(repeat, key, next));
		}
		layoutElement(body, card, repeat.body, path + ".repeat.body",
			next => { repeat.body = next; edit(); render(); });
		return;
	}
	if (Object.hasOwn(value, "recurrence")) {
		field(body, "Element JSON", path, "json", value, replace);
		return;
	}
	const types = ["unsigned", "bool", "twos_complement", "ones_complement", "sign_magnitude",
		"enum", "bits", "octets", "text", "literal"];
	field(body, "Field key", path + ".key", "text", value.key, next => { value.key = next; });
	picker(body, "Wire type", types.map(type => [type, type]), value.type || "unsigned",
		next => { value.type = next; if (next === "bool") value.number_of_bits = 1; edit(); render(); });
	field(body, "Width in bits", path + ".number_of_bits", "u64", value.number_of_bits,
		next => setEntry(value, "number_of_bits", next));
	if (value.type === "text" || value.type === "literal")
		picker(body, "Text encoding", ["default", "ascii_7", "ascii_8", "latin_1", "utf_8"].map(type => [type, type]),
			value.text_encoding || "default", next => { value.text_encoding = next; edit(); });
	if (["text", "bits", "octets"].includes(value.type))
		field(body, "Length field key", path + ".length_from", "text", value.length_from,
			next => setEntry(value, "length_from", next || undefined));
}

function typeChoices(current, all = false) {
	const types = [...primitiveTypes, ...moduleTypes.keys()];
	if (v2()) types.push(...Object.keys(records()).map(name => `record<${name}>`));
	if (all) types.push("tuple");
	return [...new Set([...types, ...types.map(type => type + "[]"), current])]
		.filter(type => type && type.length <= 31);
}

function variables() {
	const clause = clauseHere();
	if (!clause) return new Map();
	const parameters = Object.entries(pipelineHere().inputs);
	const result = new Map(parameters);
	for (const [name, spec] of parameters) {
		const pattern = owns(clause.patterns, name);
		if (pattern?.tag === "cons") {
			if (pattern.head) result.set(pattern.head, {type: spec.type.slice(0, -2)});
			if (pattern.tail) result.set(pattern.tail, {type: spec.type});
		}
		if (pattern?.tag === "record") {
			for (const [field, alias] of Object.entries(pattern.fields || {})) {
				const member = owns(members(spec.type), field);
				if (member) result.set(alias, member);
			}
		}
		if (pattern?.bind && ["present", "failed"].includes(pattern.tag))
			result.set(pattern.bind, {type: pattern.tag === "failed" ? "text" : spec.type});
	}
	return result;
}

function selectScope(kind, name, clause = 0, mode = kind === "pipeline" ? "signature" : "card") {
	view = {kind, name, clause};
	selected = undefined;
	panelMode = mode;
	byId("board").scrollTo(0, 0);
	render();
}

function selectedButton(label, active, choose, name) {
	const item = button(label, choose, name);
	if (active) item.setAttribute("aria-current", "true");
	return item;
}

function nameInput(container, label, max = 63) {
	const input = labeled(container, label, element("input"));
	input.pattern = identifierPattern;
	input.maxLength = max;
	input.title = "Begin with a letter or underscore. Use ASCII letters, digits, underscores, or hyphens.";
	return input;
}

function nameSubmission(form, label, action, icon, max = 63) {
	const input = nameInput(form, label, max);
	input.required = true;
	const submit = element("button", icon, "name-submit");
	submit.type = "submit";
	submit.setAttribute("aria-label", action);
	submit.title = action;
	form.append(submit);
	return input;
}

function namedEntry(parent, label, addLabel, table, create, record = false) {
	const form = element("form", undefined, "name-form");
	const input = nameSubmission(form, label, addLabel, "+", record ? 20 : 63);
	input.addEventListener("input", () => input.setCustomValidity(""));
	form.addEventListener("submit", event => {
		event.preventDefault();
		const name = input.value.trim();
		if (!name || Object.hasOwn(table, name)) {
			input.setCustomValidity(name ? "This name is already in use" : "Enter a name");
			input.reportValidity();
			return;
		}
		Object.defineProperty(table, name, {value: create(name), enumerable: true,
			configurable: true, writable: true});
		edit();
		if (parent.id === "project") selectScope(record ? "record" : "pipeline", name);
		else render();
	});
	parent.append(form);
}

function projectNavigation() {
	const project = byId("project");
	const clauses = byId("clause-tools");
	const pipeline = pipelineHere();
	const showActions = view.kind !== "record" && (view.kind !== "pipeline" || Boolean(clauseHere()));
	project.hidden = !v2();
	byId("action-title").hidden = byId("filter").hidden = !showActions;
	byId("scope-title").textContent = v2() ?
		view.kind === "entry" ? `Entry · ${flow.entry.name}` :
			view.kind === "record" ? `Record · ${view.name}` : `Pipeline · ${view.name}` : "Flow";
	project.replaceChildren();
	clauses.replaceChildren();
	clauses.hidden = !pipeline;
	if (!v2()) return;
	project.append(element("h2", "Project"),
		selectedButton(flow.entry.name, view.kind === "entry", () => selectScope("entry"),
			`Entry ${flow.entry.name}`),
		button("Edit entry name", () => selectScope("entry", undefined, 0, "entry")),
		element("h3", "Pipelines"));
	for (const name of Object.keys(pipelines()))
		project.append(selectedButton(name, view.kind === "pipeline" && view.name === name,
			() => selectScope("pipeline", name), `Pipeline ${name}`));
	namedEntry(project, "New pipeline name", "Add pipeline", flow.pipelines,
		() => ({inputs: {}, result: {type: "u64"}, clauses: [{patterns: {}, nodes: []}]}));
	project.append(element("h3", "Records"));
	for (const name of Object.keys(records()))
		project.append(selectedButton(name, view.kind === "record" && view.name === name,
			() => selectScope("record", name), `Record ${name}`));
	namedEntry(project, "New record name", "Add record", flow.records, () => ({}), true);
	if (!pipeline) return;
	clauses.append(selectedButton("Edit signature", panelMode === "signature",
		() => selectScope("pipeline", view.name, view.clause, "signature")));
	pipeline.clauses.forEach((_, index) => clauses.append(selectedButton(`Clause ${index + 1}`,
		view.clause === index && panelMode !== "signature",
		() => selectScope("pipeline", view.name, index, "clause"))));
	clauses.append(button("Add clause", () => {
		pipeline.clauses.push({patterns: {}, nodes: []});
		edit();
		selectScope("pipeline", view.name, pipeline.clauses.length - 1, "clause");
	}));
}

function chooseType(parent, label, type, choose) {
	picker(parent, label, typeChoices(type, true).map(value => [value, value]), type,
		value => { choose(value); edit(); render(); });
}

function optionalField(parent, label, spec) {
	picker(parent, label, [["required", "Required"], ["optional", "Optional"]],
		spec.optional ? "optional" : "required", value => {
			setEntry(spec, "optional", value === "optional" || undefined);
			edit(); render();
		});
}

function declarationRow(parent, name, remove) {
	const row = element("div", undefined, "input-row");
	const head = element("div", undefined, "element-head");
	head.append(element("span", name), button("Remove", remove, `Remove ${name}`));
	row.append(head);
	parent.append(row);
	return row;
}

function signatureInspector(panel) {
	const pipeline = pipelineHere();
	panel.append(element("h2", `${view.name} signature`), element("h3", "Parameters"));
	for (const [name, spec] of Object.entries(pipeline.inputs)) {
		const row = declarationRow(panel, name, () => {
			delete pipeline.inputs[name];
			if (pipeline.decreases === name) delete pipeline.decreases;
			for (const clause of pipeline.clauses) if (clause.patterns) delete clause.patterns[name];
			edit(); render();
		});
		chooseType(row, `${name} type`, spec.type, next => {
			spec.type = next;
			if (pipeline.decreases === name && !next.endsWith("[]")) delete pipeline.decreases;
		});
		picker(row, `${name} mode`, [["", "Required"], ["optional", "Optional"], ["outcome", "Outcome"]],
			acceptsAbsence(spec) ? spec.mode : "", value => {
				setEntry(spec, "mode", value || undefined);
				if (value && pipeline.decreases === name) delete pipeline.decreases;
				edit(); render();
			});
	}
	namedEntry(panel, "New parameter name", "Add parameter", pipeline.inputs, () => ({type: "u64"}));
	panel.append(element("h3", "Result"));
	chooseType(panel, "Result type", pipeline.result.type, next => { pipeline.result.type = next; });
	optionalField(panel, "Result presence", pipeline.result);
	const arrays = Object.entries(pipeline.inputs)
		.filter(([, spec]) => !acceptsAbsence(spec) && spec.type.endsWith("[]"))
		.map(([name]) => [name, name]);
	picker(panel, "Decreasing parameter", [["", "None"], ...arrays], pipeline.decreases || "",
		next => { setEntry(pipeline, "decreases", next || undefined); edit(); });
}

function entryInspector(panel) {
	const form = element("form", undefined, "name-form");
	const input = nameSubmission(form, "Entry name", "Apply name", "✓");
	input.value = flow.entry.name;
	form.addEventListener("submit", event => {
		event.preventDefault();
		flow.entry.name = input.value;
		edit();
		render();
	});
	panel.append(element("h2", "Entry name"), form);
}

function recordInspector(panel) {
	const record = owns(records(), view.name);
	panel.append(element("h2", `Record ${view.name}`));
	for (const [name, spec] of Object.entries(record)) {
		const row = declarationRow(panel, name, () => { delete record[name]; edit(); render(); });
		chooseType(row, `${name} type`, spec.type, next => { spec.type = next; });
		optionalField(row, `${name} presence`, spec);
	}
	namedEntry(panel, "New field name", "Add record field", record, () => ({type: "u64"}));
}

function patternOptions(spec) {
	if (spec.mode === "outcome") return [["present", "Present"], ["absent", "Absent"], ["failed", "Failed"]];
	if (spec.mode === "optional") return [["present", "Present"], ["absent", "Absent"]];
	if (spec.type === "bool") return [["true", "True"], ["false", "False"]];
	if (spec.type.endsWith("[]")) return [["empty", "Empty array"], ["cons", "Head and tail"]];
	if (members(spec.type)) return [["record", "Record fields"]];
	return [];
}

function patternEditor(panel, clause, name, spec, onAlias) {
	const row = element("div", undefined, "input-row");
	const pattern = owns(clause.patterns, name);
	const options = [["wildcard", "Any"], ...patternOptions(spec)];
	if (pattern && !options.some(([tag]) => tag === pattern.tag))
		options.push([pattern.tag, `Incompatible pattern (${pattern.tag})`]);
	picker(row, `${name} pattern`, options, pattern?.tag || "wildcard", tag => {
		clause.patterns ||= {};
		setEntry(clause.patterns, name, tag === "wildcard" ? undefined :
			tag === "record" ? {tag, fields: {}} : {tag});
		edit(); render();
	});
	const binder = (label, map, key) => {
		const control = nameInput(row, label);
		control.value = owns(map, key) || "";
		control.addEventListener("input", () => {
			setEntry(map, key, control.value || undefined);
			edit();
			onAlias();
		});
	};
	if (pattern?.tag === "cons") {
		binder(`${name} head name`, pattern, "head");
		binder(`${name} tail name`, pattern, "tail");
	}
	if (pattern?.tag === "present" || pattern?.tag === "failed")
		binder(`${name} binding name`, pattern, "bind");
	if (pattern?.tag === "record") {
		pattern.fields ||= {};
		for (const key of Object.keys(members(spec.type) || {}))
			binder(`${name} field ${key} name`, pattern.fields, key);
	}
	panel.append(row);
}

function clauseInspector(panel) {
	const pipeline = pipelineHere();
	const clause = clauseHere();
	const index = view.clause;
	const controls = element("div", undefined, "layout-tools");
	const move = offset => {
		const clauses = pipeline.clauses;
		[clauses[index], clauses[index + offset]] = [clauses[index + offset], clauses[index]];
		edit();
		selectScope("pipeline", view.name, index + offset, "clause");
	};
	if (index) controls.append(button("Move earlier", () => move(-1)));
	if (index + 1 < pipeline.clauses.length) controls.append(button("Move later", () => move(1)));
	controls.append(button("Remove clause", () => {
		clearDrafts(draftPrefix());
		pipeline.clauses.splice(index, 1);
		edit();
		selectScope("pipeline", view.name, Math.max(0, index - 1), "clause");
	}));
	panel.append(element("h2", `Clause ${index + 1}`), controls, element("h3", "Match"));
	const parameters = Object.entries(pipeline.inputs);
	if (!parameters.length) panel.append(element("p", "This pipeline takes no parameters."));
	const result = element("section", undefined, "clause-result");
	const updateResult = () => clauseResult(result, pipeline, clause);
	for (const [name, spec] of parameters) patternEditor(panel, clause, name, spec, () => {
		board();
		updateResult();
	});
	panel.append(result);
	updateResult();
}

function clauseResult(panel, pipeline, clause) {
	panel.replaceChildren(element("h3", "Result"));
	picker(panel, "Clause result", [["return", "Return a value"], ["tailcall", "Tail call"]],
		clause.tailcall ? "tailcall" : "return", next => {
			clearDrafts(draftKey("clause."));
			if (next === "tailcall") {
				delete clause.return;
				clause.tailcall = {pipeline: view.name, inputs: {}};
			} else {
				delete clause.tailcall;
			}
			edit(); render();
		});
	if (!clause.tailcall) {
		bindingRow(panel, {...pipeline.result, name: "Return", allowAbsent: pipeline.result.optional}, clause.return,
			value => setEntry(clause, "return", value));
		return;
	}
	const names = Object.keys(pipelines());
	picker(panel, "Tail target", names.map(name => [name, name]), clause.tailcall.pipeline, next => {
		clearDrafts(draftKey("clause."));
		clause.tailcall = {pipeline: next, inputs: {}};
		edit(); render();
	});
	const target = owns(pipelines(), clause.tailcall.pipeline);
	if (!target) return;
	const inputs = clause.tailcall.inputs ||= {};
	for (const port of portDefinitions(target.inputs))
		bindingRow(panel, port, owns(inputs, port.name), value => setEntry(inputs, port.name, value));
}

function clearDrafts(prefix) {
	for (const key of drafts.keys()) if (key.startsWith(prefix)) drafts.delete(key);
}

function inspector() {
	const panel = byId("inspector");
	const card = cardById(selected);
	panel.replaceChildren();
	if (v2() && view.kind === "entry" && panelMode === "entry") return entryInspector(panel);
	if (v2() && view.kind === "record") return recordInspector(panel);
	if (v2() && view.kind === "pipeline") {
		if (panelMode === "signature" || !clauseHere()) return signatureInspector(panel);
		if (panelMode === "clause" || !card) return clauseInspector(panel);
	}
	if (!card) {
		panel.append(element("h2", "Card configuration"), element("p", "Select a card to edit its settings and connections."));
		return;
	}
	const heading = element("div", undefined, "config-heading");
	const def = cardDefinition(card);
	const actionName = def?.label || cardAction(card);
	heading.append(element("h2", actionName), button("Delete card", () => {
		graph().nodes = nodes().filter(node => node !== card);
		for (const other of nodes()) {
			for (const [name, binding] of Object.entries(other.inputs || {}))
				if (binding?.node === card.id) delete other.inputs[name];
		}
		const clause = clauseHere();
		if (clause?.return?.node === card.id) delete clause.return;
		for (const [name, binding] of Object.entries(clause?.tailcall?.inputs || {}))
			if (binding?.node === card.id) delete clause.tailcall.inputs[name];
		for (const key of drafts.keys()) if (key.startsWith(draftKey(card.id + "."))) drafts.delete(key);
		selected = undefined; edit(); render();
	}));
	panel.append(heading, element("small", card.id));
	const name = field(panel, "Card name", draftKey(card.id + ".label"), "text", customName(card), text => {
		const label = text.trim() || undefined;
		if (label === card.label) return;
		setEntry(card, "label", label);
		board();
	});
	name.placeholder = actionName;
	if (!def) return;
	if (!card.call) card.settings ||= {};
	card.inputs ||= {};
	if (def.settings.length) {
		panel.append(element("h3", "Settings"));
		const settings = element("form");
		settings.addEventListener("submit", event => event.preventDefault());
		for (const setting of def.settings)
			if (!(card.action === "vmf.layout" && setting.name === "elements")) addSetting(settings, card, setting);
		panel.append(settings);
	}
	if (card.action === "vmf.layout") {
		panel.append(element("h3", "Wire order"));
		if (!Array.isArray(card.settings.elements)) {
			field(panel, "Elements JSON", draftKey(card.id + ".elements"), "json", card.settings.elements,
				next => { card.settings.elements = next; });
			panel.append(button("Refresh layout", render));
		} else layoutFields(panel, card, card.settings.elements, draftKey(card.id + ".elements"));
	}
	if (def.inputs.length) {
		panel.append(element("h3", "Inputs"));
		const form = element("form");
		form.addEventListener("submit", event => event.preventDefault());
		for (const port of ports(card)) bindRow(form, card, port);
		for (const port of def.inputs.filter(port => port.indexed)) {
			const type = concrete(port.type, card);
			const addInput = button("Add input", () => {
				let index = 0;
				while (Object.hasOwn(card.inputs, `${port.name}.${index}`)) ++index;
				card.inputs[`${port.name}.${index}`] = {type: type === "any" ? "text" : type,
					value: defaultLiteral(type)};
				edit(); render();
			}, `Add ${port.name} input`);
			addInput.disabled = type.startsWith("?");
			form.append(addInput);
		}
		panel.append(form);
	}
}

function render() {
	projectNavigation();
	refreshPalette();
	board();
	inspector();
}

async function refreshRun() {
	const run = await api("status");
	const signature = JSON.stringify(run);
	if (signature === lastStatus) return;
	lastStatus = signature;
	const state = byId("state");
	state.dataset.running = run.running;
	state.textContent = run.running ? "Running" : "Stopped";
	byId("start").disabled = run.running;
	byId("stop").disabled = !run.running;
	byId("run-diagnostic").textContent = run.diagnostic || "";
	const rows = byId("outcomes");
	rows.replaceChildren();
	for (const outcome of [...run.outcomes].reverse()) {
		const row = element("tr");
		const outcomeCell = element("td", outcome.status);
		outcomeCell.dataset.status = outcome.status;
		const card = cardReference(outcome.node, outcome.label);
		const cardCell = element("td", card);
		if (outcome.pipeline) cardCell.append(element("small", outcome.clause ?
			`${outcome.pipeline} · clause ${outcome.clause}` : outcome.pipeline, "outcome-location"));
		row.append(element("td", outcome.event), cardCell,
			outcomeCell, element("td", outcome.diagnostic));
		rows.append(row);
	}
}

const dictionary = value => value && typeof value === "object" && !Array.isArray(value);
const validNodes = (list, version2) => Array.isArray(list) && list.length <= 256 &&
	list.every(card => typeof card?.id === "string" &&
		(typeof card.action === "string" || (version2 && typeof card.call === "string")) &&
		["settings", "inputs"].every(key => card[key] === undefined || dictionary(card[key])));

function validProject(value) {
	const typedDictionary = map => dictionary(map) && Object.values(map)
		.every(value => typeof value?.type === "string");
	return typeof value.entry?.name === "string" && validNodes(value.entry.nodes, true) &&
		dictionary(value.records) && Object.values(value.records).every(typedDictionary) &&
		dictionary(value.pipelines) && Object.values(value.pipelines).every(define =>
			typedDictionary(define?.inputs) && typeof define.result?.type === "string" &&
			Array.isArray(define.clauses) && define.clauses.every(clause =>
				validNodes(clause?.nodes, true) &&
				(clause.patterns === undefined || dictionary(clause.patterns)) &&
				(clause.tailcall === undefined || dictionary(clause.tailcall))));
}

function openFlow(value) {
	if (!(value?.format === "stream-pipeline/1" && validNodes(value.nodes, false)) &&
		!(value?.format === "stream-pipeline/2" && validProject(value)))
		throw Error("Expected a stream-pipeline/1 flow or a stream-pipeline/2 project");
	flow = value;
	drafts.clear();
	view = {kind: "entry"};
	panelMode = "card";
	selected = nodes()[0]?.id;
	render();
}

function flowText() {
	if (drafts.size) throw Error("Complete the highlighted values first");
	return pretty(flow) + "\n";
}

async function init() {
	flow = empty();
	const [catalog, types] = await Promise.all([api("catalog"), api("types")]);
	for (const action of catalog) actions.set(action.name, action);
	for (const type of types) moduleTypes.set(type.name, type.literal);
	refreshPalette();
	try { openFlow(await api("flow")); notice("Ready"); }
	catch (error) { render(); notice(error.message, true); }
	byId("filter").addEventListener("input", refreshPalette);
	byId("monitor-toggle").addEventListener("click", event => {
		const toggle = event.currentTarget;
		const log = byId("monitor-scroll");
		log.hidden = !log.hidden;
		const label = log.hidden ? "Show event log" : "Hide event log";
		toggle.setAttribute("aria-expanded", String(!log.hidden));
		toggle.setAttribute("aria-label", label);
		toggle.title = label;
	});
	byId("import").addEventListener("click", () => byId("file").click());
	byId("file").addEventListener("change", async event => {
		try {
			if (!event.target.files.length) return;
			openFlow(parse(await event.target.files[0].text()));
			edit();
			notice("Imported flow · unsaved changes");
		} catch (error) {
			notice(error.message, true);
		} finally {
			event.target.value = "";
		}
	});
	runClick("export", async () => {
		const link = element("a");
		const url = URL.createObjectURL(new Blob([flowText()], {type: "application/json"}));
		link.href = url;
		link.download = "flow.json";
		link.click();
		setTimeout(() => URL.revokeObjectURL(url), 1000);
	});
	runClick("validate", async () => notice((await api("validate", "POST", flowText())).message));
	runClick("save", async () => {
		const snapshot = flowText();
		const result = await api("flow", "POST", snapshot);
		dirty = drafts.size > 0 || snapshot !== pretty(flow) + "\n";
		notice(dirty ? "Saved snapshot · unsaved changes" : result.message);
	});
	runClick("start", async () => {
		const result = await api("start", "POST");
		notice(dirty ? "Started saved flow · edits are unsaved" : result.message);
		await refreshRun();
	});
	runClick("stop", async () => {
		notice((await api("stop", "POST")).message);
		await refreshRun();
	});
	new ResizeObserver(() => requestAnimationFrame(wires)).observe(byId("board"));
	byId("board").addEventListener("scroll", () => requestAnimationFrame(wires));
	await refreshRun();
	setInterval(() => refreshRun().catch(() => {}), 600);
}

init().catch(error => notice(error.message, true));
