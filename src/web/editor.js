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
const literalTypes = () => [...primitiveTypes, ...[...moduleTypes]
	.filter(([, form]) => form !== "none").map(([name]) => name)];
const integerBounds = {
	i64: [-(1n << 63n), (1n << 63n) - 1n],
	u64: [0n, (1n << 64n) - 1n],
};
const decimalInteger = /^-?\d+$/;
const numericType = type => type === "f64" || Object.hasOwn(integerBounds, type);
const arithmeticActions = new Set(["core.add", "core.subtract", "core.multiply", "core.divide", "core.equal"]);
const integerRoundAction = "core.round";
const groups = {core: "Logic", array: "Arrays", file: "Files", udp: "UDP",
	multicast: "Multicast", tak: "TAK", cot: "CoT", xml: "XML", json: "JSON",
	vmf: "VMF", "vmf.field": "VMF Fields", "vmf.fields": "VMF Field Batches",
	call: "Pipelines", record: "Records", tuple: "Tuples", optional: "Optionals"};
const actions = new Map();
const cards = new Map();
const mappingAnchors = new Map();
const parameterAnchors = new Map();
const resultAnchors = new Map();
let flow;
let selected;
let view = {kind: "entry"};
let panelMode = "card";
let selectedVmfElement;
let selectedVmfMapping;
let selectedLatticeOutput;
let selectedForm;
let dirty = false;
let lastStatus;
const drafts = new Map();
const clauseIds = new WeakMap();
let nextClauseId = 0;
const empty = () => ({format: "stream-pipeline/3", entry: {name: "main", nodes: []},
	records: {}, pipelines: {}});
const parse = text => JSON.parse(text, (_, value, context) =>
	typeof value === "number" && !Number.isSafeInteger(value) &&
	context && decimalInteger.test(context.source) ? JSON.rawJSON(context.source) : value);
const pretty = value => JSON.stringify(value, null, 2);
const exactLists = () => flow.format === "stream-pipeline/3";
const isProject = () => exactLists() || flow.format === "stream-pipeline/2";
const listParts = type => /^(.*)\[(0|[1-9][0-9]*|N(?:-1)?)?\]$/.exec(type);
function composite(type) {
	const match = /^(optional|tuple)<(.+)>$/.exec(type);
	if (!match) return undefined;
	const parts = [];
	let depth = 0, start = 0;
	const inner = match[2];
	for (let i = 0; i < inner.length; ++i) {
		if (inner[i] === "<") ++depth;
		if (inner[i] === ">") {
			--depth;
			if (depth < 0) return undefined;
		}
		if (inner[i] === "," && !depth) {
			parts.push(inner.slice(start, i));
			start = i + 1;
		}
	}
	parts.push(inner.slice(start));
	if (depth || parts.some(part => !part) ||
		(match[1] === "optional" ? parts.length !== 1 : ![2, 3].includes(parts.length)))
		return undefined;
	return {kind: match[1], parts};
}

function matches(expected, actual, bindings = new Map(), lift = true) {
	if (/^\$[A-Z]$/.test(expected)) {
		if (bindings.has(expected)) return bindings.get(expected) === actual;
		bindings.set(expected, actual);
		return true;
	}
	if (expected === "any" || expected === actual) return true;
	const wanted = composite(expected), given = composite(actual);
	if (wanted?.kind === "optional" && given?.kind !== "optional" && lift)
		return matches(wanted.parts[0], actual, bindings, false);
	if (wanted) return wanted.kind === given?.kind && wanted.parts.length === given.parts.length &&
		wanted.parts.every((part, index) => matches(part, given.parts[index], bindings, false));
	const list = listParts(expected), source = listParts(actual);
	return Boolean(list && source && (list[2] === source[2] ||
		exactLists() && [undefined, "N"].includes(list[2])) &&
		matches(list[1], source[1], bindings, false));
}

function bindingType(binding, visited, memo) {
	const source = cardById(binding?.node);
	const output = source && outputPorts(source).find(item =>
		item.port.name === binding.output);
	return output ? concrete(output.port.type, output.card, undefined, visited, memo) :
		binding?.type || (binding?.var && variables().get(binding.var)?.type);
}

function concrete(type, card, skip, visited = new Set(), memo = new Map()) {
	if (type.includes("$type")) {
		const item = card?.settings?.type || "?";
		if (exactLists() && card?.action === "array.make" && type === "$type[]")
			return `${item}[${ports(card).filter(port => port.family).length}]`;
		return type.replaceAll("$type", item);
	}
	const batch = exactLists() && card?.action?.startsWith("vmf.fields.") && type === "field[]";
	if (!card || (!batch && !/\$[A-Z]/.test(type)) || visited.has(card)) return type;
	if (!skip && memo.get(card)?.has(type)) return memo.get(card).get(type);
	visited.add(card);
	let result = type;
	if (batch) {
		const sizes = ["values", "occurrences"].map(name =>
			listParts(bindingType(card.inputs?.[name], visited, memo))?.[2]);
		if (decimalInteger.test(sizes[0]) && sizes[0] === sizes[1]) result = `field[${sizes[0]}]`;
	} else {
		const bindings = new Map();
		for (const port of ports(card)) {
			if (port.name === skip || !/\$[A-Z]/.test(port.type)) continue;
			const actual = bindingType(card.inputs?.[port.name], visited, memo);
			if (actual && !/[$?]/.test(actual)) matches(port.type, actual, bindings);
		}
		result = type.replace(/\$[A-Z]/g, name => bindings.get(name) || name);
	}
	visited.delete(card);
	if (!skip) {
		if (!memo.has(card)) memo.set(card, new Map());
		memo.get(card).set(type, result);
	}
	return result;
}

function supportedType(type, names, symbolic = false) {
	const list = listParts(type);
	if (list) return (list[2] === undefined ? !exactLists() :
		list[2] === "N" ? symbolic : decimalInteger.test(list[2])) &&
		supportedType(list[1], names);
	const nested = composite(type);
	if (nested?.kind === "optional")
		return supportedType(nested.parts[0], typeChoices());
	return nested ? nested.parts.every(part => supportedType(part, names)) : names.includes(type);
}

const owns = (map, name) => map && Object.hasOwn(map, name) ? map[name] : undefined;
const records = () => flow.records || {};
const pipelines = () => flow.pipelines || {};
const recordName = type => /^record<([^>]+)>$/.exec(type || "")?.[1];
const members = type => owns(records(), recordName(type));
const pipelineHere = () => view.kind === "pipeline" ? owns(pipelines(), view.name) : undefined;
const clauseHere = () => pipelineHere()?.clauses[view.clause];
const graph = () => !isProject() ? flow : view.kind === "entry" ? flow.entry :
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
const outputPort = spec => ({
	name: "value", type: spec?.optional ? `optional<${spec.type}>` : spec?.type || "?",
});
const optionalMapLabels = new Map([["optional.map", "Optional Map"],
	["optional.flat-map", "Optional Flat Map"]]);

function optionalMapPorts(action, pipeline) {
	if (!pipeline) return undefined;
	const params = Object.values(pipeline.inputs);
	if (params.length !== 1 || acceptsAbsence(params[0])) return undefined;
	const result = outputPort(pipeline.result).type;
	if (action === "optional.flat-map" && composite(result)?.kind !== "optional") return undefined;
	return {input: `optional<${params[0].type}>`,
		output: action === "optional.map" ? `optional<${result}>` : result};
}

function reachesPipeline(name, target, seen = new Set()) {
	if (name === target) return true;
	if (seen.has(name)) return false;
	seen.add(name);
	const reaches = next => next && reachesPipeline(next, target, seen);
	return owns(pipelines(), name)?.clauses.some(clause =>
		reaches(clause.tailcall?.pipeline) || clause.nodes.some(node =>
			reaches(node.call) || (optionalMapLabels.has(node.action) && reaches(node.settings?.pipeline))));
}

function cardDefinition(card) {
	if (isProject() && optionalMapLabels.has(card.action)) {
		const target = card.settings?.pipeline;
		const signature = optionalMapPorts(card.action, owns(pipelines(), target));
		const title = optionalMapLabels.get(card.action);
		return {label: target ? `${title} · ${target}` : title, settings: [{name: "pipeline"}],
			inputs: [{name: "value", type: signature?.input || "optional<$A>"}],
			outputs: [{name: "value", type: signature?.output || "?"}]};
	}
	if (card.call) {
		const definition = owns(pipelines(), card.call);
		return definition && {label: cardAction(card), settings: [],
			inputs: portDefinitions(definition.inputs), outputs: [outputPort(definition.result)]};
	}
	if (isProject() && (card.action === "record.make" || card.action === "record.get")) {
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
const vmfBoardCard = card => card?.action === "vmf.message";
const latticeBoardCard = card => card?.action === "lattice.entity.stream";
const vmfMappings = card => vmfBoardCard(card) && Array.isArray(card.subcards) ?
	card.subcards : [];
const latticeMappings = card => latticeBoardCard(card) &&
	Array.isArray(card.subcards) ? card.subcards : [];
const formSubcards = card => (cardDefinition(card)?.subcards || [])
	.filter(item => item.editor === "form");

function outputPorts(card) {
	const ports = (cardDefinition(card)?.outputs || []).map(port => ({port, card}));
	for (const mapping of latticeMappings(card)) {
		const port = cardDefinition(mapping)?.outputs?.[0];
		if (port) ports.push({port: {...port, name: mapping.id}, card: mapping});
	}
	return ports;
}
const mappingDraftName = (card, owner) => owner ?
	JSON.stringify([owner.id, card.id]) : card.id;

function notice(text, error = false) {
	byId("notice").textContent = text;
	byId("notice").dataset.error = error;
}

function edit() {
	byId("memory-estimate").hidden = true;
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
		action.name !== "vmf.field" && action.name !== "vmf.message-assembly" &&
		(action.name !== "vmf.message" || exactLists()) &&
		(view.kind !== "pipeline" || action.callable));
	if (isProject()) {
		for (const [name, label] of optionalMapLabels) available.push({name, label});
		if (Object.keys(records()).length) {
			for (const name of ["record.make", "record.get"])
				available.push({name, label: cardDefinition({action: name}).label});
		}
		for (const name of Object.keys(pipelines()))
			if (view.kind !== "pipeline" || view.name !== name)
				available.push({name: "call." + name, label: "Call " + name, call: name});
	}
	for (const action of available) {
		const group = action.name.startsWith("vmf.field.") ? "vmf.field" :
			action.name.startsWith("vmf.fields.") ? "vmf.fields" : groupOf(action.name);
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
	if (action.name === "vmf.layout" || vmfBoardCard(card)) Object.assign(card.settings,
		{message_standard: "MIL-STD-6017B", elements: []});
	if (vmfBoardCard(card)) {
		card.settings.max_working_bytes = 65536;
		card.subcards = [];
	}
	if (latticeBoardCard(card)) card.subcards = [];
	if (groupOf(action.name) === "record")
		card.settings.type = `record<${Object.keys(records())[0]}>`;
	if (arithmeticActions.has(action.name) || action.name === integerRoundAction)
		card.settings.type = "i64";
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
	for (const child of [card, ...vmfMappings(card)]) {
		for (const binding of Object.values(child.inputs || {})) {
			const source = cardById(binding?.node);
			if (source) depth = Math.max(depth, cardDepth(source, memo, visited) + 1);
		}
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

function bindingLabel(name, type, binding, showLiteral = false) {
	if (binding?.node) {
		const source = customName(cardById(binding.node)) || binding.node;
		return `${name} ← ${source}.${binding.output}`;
	}
	if (binding?.var) return `${name} ← ${binding.var}`;
	if (binding?.absent) return `${name} · absent`;
	if (showLiteral && binding?.type && binding.value !== undefined) {
		const value = JSON.stringify(binding.value);
		if (value && value.length <= 36) return `${name} · ${type} = ${value}`;
	}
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
	mappingAnchors.clear();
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
		tile.dataset.selected = card.id === selected && panelMode === "card";
		tile.dataset.group = card.call ? "call" : groupOf(card.action);
		tile.dataset.source = Boolean(def?.source);
		const name = customName(card);
		const comment = card.action === "core.comment";
		if (comment) tile.classList.add("comment");
		if (name) tile.setAttribute("aria-description", name);
		tile.append(element("b", name || def?.label || cardAction(card)),
			element("small", card.id));
		if (comment && typeof card.settings?.text === "string")
			tile.append(element("p", card.settings.text, "comment-text"));
		const anchors = {input: new Map(), output: new Map()};
		const forms = formSubcards(card);
		const formTiles = new Map(forms.map(form => [form, formSubcardTile(card, form)]));
		for (const port of ports(card)) {
			const binding = owns(card.inputs, port.name);
			const point = boardInput(port, card, binding, card.action === "core.constant");
			const form = forms.find(item => item.inputs.includes(port.family || port.name));
			anchors.input.set(port.name, point);
			(formTiles.get(form) || tile).append(point);
		}
		for (const name of Object.keys(card.inputs || {})) {
			if (anchors.input.has(name)) continue;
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
		const column = columns.get(depth);
		if (vmfBoardCard(card) || latticeBoardCard(card) || formTiles.size) {
			const cluster = element("section", undefined, vmfBoardCard(card) ?
				"card-cluster vmf-cluster" : latticeBoardCard(card) ?
					"card-cluster lattice-cluster" : "card-cluster");
			cluster.dataset.owner = card.id;
			cluster.setAttribute("aria-label", `${name || def?.label || card.id} sub-cards`);
			cluster.append(tile);
			if (vmfBoardCard(card)) renderVmfBoard(cluster, card);
			if (latticeBoardCard(card)) renderLatticeBoard(cluster, card, anchors);
			cluster.append(...formTiles.values());
			column.append(cluster);
		} else column.append(tile);
	}
	for (const depth of [...columns.keys()].sort((a, b) => a - b)) container.append(columns.get(depth));
	scopeCards(container, true);
	requestAnimationFrame(wires);
}

function boardInput(port, card, binding, showLiteral) {
	const label = bindingLabel(port.name, concrete(port.type, card), binding, showLiteral);
	const point = element("span", label, binding ? "port bound" : "port");
	point.dataset.input = port.name;
	if (binding?.node) point.title = `${binding.node}.${binding.output}`;
	return point;
}

function formSubcardTile(card, descriptor) {
	const tile = button("", () => {
		selected = card.id;
		selectedForm = descriptor.id;
		panelMode = "form-subcard";
		render();
	}, `Configure ${descriptor.label}`);
	tile.className = "board-subcard form-subcard";
	tile.dataset.selected = card.id === selected && panelMode === "form-subcard" &&
		selectedForm === descriptor.id;
	tile.append(element("b", descriptor.label));
	return tile;
}

function selectLatticeOutput(card, mapping) {
	selected = card.id;
	selectedLatticeOutput = mapping;
	panelMode = "lattice-subcard";
	render();
}

function renderLatticeBoard(cluster, card, anchors) {
	const root = element("div", undefined, "lattice-cluster-fields");
	root.append(element("div", "Subscribed field outputs", "lattice-cluster-label"));
	const mappings = latticeMappings(card);
	if (!mappings.length)
		root.append(element("small", "Add an output to select a Lattice field."));
	for (const mapping of mappings) {
		const def = cardDefinition(mapping);
		const port = def?.outputs?.[0];
		const tile = element("section", undefined, "board-subcard lattice-subcard");
		tile.dataset.latticeOutput = mapping.id;
		tile.dataset.selected = card.id === selected &&
			panelMode === "lattice-subcard" &&
			selectedLatticeOutput === mapping;
		tile.setAttribute("aria-label", mapping.id || "Lattice field output");
		const header = button("", () => selectLatticeOutput(card, mapping),
			`Configure ${mapping.id || "Lattice field output"}`);
		header.className = "lattice-subcard-heading";
		header.append(element("b", mapping.id || "Unnamed output"),
			element("small", def?.label || mapping.action || "Unknown action"));
		tile.append(header);
		if (port) {
			const point = element("span",
				`${mapping.id} · ${concrete(port.type, mapping)} ∘`,
				"port output");
			anchors.output.set(mapping.id, point);
			tile.append(point);
		} else tile.append(element("span", "invalid output", "port error"));
		root.append(tile);
	}
	cluster.append(root);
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
		if (to.dataset.mapping) {
			context.beginPath();
			context.arc(x2, y2, 2.5, 0, Math.PI * 2);
			context.fillStyle = context.strokeStyle;
			context.fill();
		}
	};
	for (const card of nodes()) {
		for (const [name, binding] of Object.entries(card.inputs || {}))
			link(binding, cards.get(card.id)?.input.get(name));
		for (const mapping of vmfMappings(card))
			for (const [name, binding] of Object.entries(mapping.inputs || {}))
				link(binding, mappingAnchors.get(mapping)?.get(name));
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

function occurrenceInput(parent, title, key, value, change, levels = []) {
	const group = element("fieldset", undefined, "number-array");
	group.append(element("legend", title));
	const items = Array.isArray(value) ? value.slice() : [];
	const redraw = () => { change(items.slice()); edit(); render(); };
	items.forEach((item, index) => {
		const row = element("div", undefined, "number-array-item");
		const label = `${title} item ${index + 1}`;
		const input = field(row, label, `${key}.${index}`, "u64", item, next => {
			items[index] = next;
			change(items.slice());
		}, true);
		if (levels[index]) {
			const level = levels[index];
			input.setAttribute("aria-description", level.label);
			if (level.maximum > 0n) input.max = String(level.maximum - 1n);
			row.prepend(element("span", level.label));
		}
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

function booleanField(parent, title, value, change, optional = false) {
	const row = element("div", undefined, "boolean-field");
	const input = labeled(row, title, element("input"));
	input.type = "checkbox";
	const label = input.parentElement;
	const control = element("span", undefined, "boolean-control");
	const track = element("span", undefined, "boolean-track");
	const status = element("span");
	track.setAttribute("aria-hidden", "true");
	status.setAttribute("aria-hidden", "true");
	control.append(input, track, status);
	label.append(control);

	const reset = optional ? button("Use default", () => {
		update(undefined);
		input.focus();
	}, `Use default for ${title}`) : null;
	if (reset) row.append(reset);

	function paint(next) {
		const unset = next === undefined;
		const invalid = !unset && typeof next !== "boolean";
		input.checked = next === true;
		input.indeterminate = unset || invalid;
		status.textContent = invalid ? "Invalid value" : unset ?
			(optional ? "Default" : "Unset") : (next ? "On" : "Off");
		if (input.indeterminate)
			input.setAttribute("aria-description", status.textContent);
		else input.removeAttribute("aria-description");
		if (invalid) input.setAttribute("aria-invalid", "true");
		else input.removeAttribute("aria-invalid");
		if (reset) reset.disabled = unset;
	}

	function update(next) {
		change(next);
		edit();
		paint(next);
	}

	input.addEventListener("change", () => update(input.checked));
	paint(value);
	parent.append(row);
	return input;
}

function field(parent, title, key, type, value, change, required = false,
	multilineText = false) {
	if (type === "bool") return booleanField(parent, title, value, change);
	const form = moduleTypes.get(type);
	const isText = type === "text" || form === "text";
	const isNumber = numericType(type);
	const multiline = multilineText || form === "json" || type === "bits" ||
		composite(type) || listParts(type);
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

function vmfLayoutEntries(elements) {
	const entries = [];
	function visit(node, ancestors, levels) {
		if (Array.isArray(node)) {
			for (const child of node) visit(child, ancestors, levels);
		} else if (node && typeof node === "object") {
			const kind = ["optional", "repeat", "recurrence"].find(name => Object.hasOwn(node, name)) || "field";
			entries.push({node, kind, ancestors, levels});
			if (kind === "optional") visit(node.optional, [...ancestors, node], levels);
			if (kind === "repeat" || kind === "recurrence") {
				const repeat = node[kind];
				if (!repeat || typeof repeat !== "object") return;
				const value = repeat.count ?? repeat.maximum;
				const count = pretty(value);
				const maximum = count && decimalInteger.test(count) ? BigInt(count) : 0n;
				const label = node.key || `Repeat level ${levels.length + 1}`;
				visit(repeat.body, [...ancestors, node], [...levels, {label, maximum}]);
			}
		}
	}
	visit(elements, [], []);
	return entries;
}

function vmfElementKind(node) {
	if (Array.isArray(node)) return "group";
	if (!node || typeof node !== "object") return "invalid";
	return ["optional", "repeat", "recurrence"].find(key => Object.hasOwn(node, key)) || "field";
}

function vmfOptionalGroup(node) {
	return ["group", "optional", "repeat", "recurrence"].includes(vmfElementKind(node.optional));
}

function vmfFieldType(node) {
	const wire = node.type || "unsigned";
	if (node.scale || wire === "unsigned" || wire === "enum") return "u64";
	if (["twos_complement", "ones_complement", "sign_magnitude"].includes(wire)) return "i64";
	return wire === "literal" ? "text" : wire;
}

function vmfElementName(node, lower = false) {
	const kind = vmfElementKind(node);
	const name = kind === "optional" ? (vmfOptionalGroup(node) ? "Optional group" : "Optional field") :
		kind === "recurrence" ? "Indicator recurrence" :
		kind === "repeat" ? (Object.hasOwn(node.repeat || {}, "count") ? "Fixed repeat" : "Counted repeat") :
		kind === "group" ? "Group" : kind === "field" ? "Field" : "Invalid element";
	return lower ? name.toLowerCase() : name;
}

function vmfChildren(node) {
	const kind = vmfElementKind(node);
	if (kind === "group") return node.map((value, i) => [node, i]);
	if (kind === "optional") return [[node, kind]];
	if ((kind === "repeat" || kind === "recurrence") && dictionary(node[kind]))
		return [[node[kind], "body"]];
	return [];
}

function vmfElementSlot(card, target) {
	const root = card.settings.elements;
	const prefix = draftKey(card.id + ".elements");
	const work = Array.isArray(root) ? root.map((_, i) => [root, i, prefix + "." + i]) : [];
	while (work.length) {
		const [parent, key, path] = work.pop();
		const node = parent[key];
		if (node === target) return {parent, key, path};
		const kind = vmfElementKind(node);
		const base = kind === "optional" ? path : path + "." + kind;
		for (const [container, child] of vmfChildren(node))
			work.push([container, child, base + "." + child]);
	}
}

function vmfMappingChoices(node, levels) {
	const kind = vmfElementKind(node);
	if (kind === "optional" && vmfOptionalGroup(node)) return ["vmf.group-presence"];
	if (kind === "recurrence") return ["vmf.repeat-count"];
	if (kind !== "field") return [];
	const type = vmfFieldType(node);
	const choices = [`vmf.field.${type}`];
	if (levels.length) choices.push(`vmf.fields.${type}`);
	return choices.filter(name => actions.has(name));
}

function vmfMappingTargets(card) {
	const entries = new Map();
	for (const entry of vmfLayoutEntries(card.settings?.elements)) {
		const key = entry.node.key;
		if (typeof key !== "string" || !key) continue;
		entries.set(key, entries.has(key) ? undefined : entry);
	}
	return entries;
}

function mappingTarget(mapping, targets) {
	const entry = targets.get(mapping.settings?.key);
	return entry && vmfMappingChoices(entry.node, entry.levels).includes(mapping.action) ?
		entry.node : undefined;
}

const mappingPorts = mapping => ports(mapping).filter(port => port.name !== "layout");

function mappingCaption(mapping) {
	if (mapping.action.startsWith("vmf.fields.")) return "Batch";
	if (mapping.inputs?.occurrence?.node || mapping.inputs?.occurrence?.var) return "Wired occurrence";
	const path = mapping.inputs?.occurrence?.value ?? mapping.settings?.occurrence;
	if (Array.isArray(path) && path.length) return `Occurrence ${JSON.stringify(path)}`;
	if (mapping.action === "vmf.group-presence") return "Presence";
	if (mapping.action === "vmf.repeat-count") return "Count";
	return "Value";
}

function selectVmfElement(card, node, mapping) {
	selected = card.id;
	selectedVmfElement = node;
	selectedVmfMapping = mapping;
	panelMode = node ? "vmf-element" : "vmf-orphans";
	render();
}

function boardMapping(card, node, mapping) {
	const row = button("", () => selectVmfElement(card, node, mapping),
		`Configure ${node?.key || "unresolved mapping"} ${mappingCaption(mapping)}`);
	row.className = "vmf-mapping-row";
	row.dataset.mapping = mapping.id;
	row.append(element("small", mappingCaption(mapping)));
	const anchors = new Map();
	for (const port of mappingPorts(mapping)) {
		const binding = mapping.inputs?.[port.name];
		if (port.name === "occurrence" && !binding) continue;
		const point = boardInput(port, mapping, binding, true);
		point.dataset.mapping = mapping.id;
		row.append(point);
		anchors.set(port.name, point);
	}
	mappingAnchors.set(mapping, anchors);
	return row;
}

function renderVmfBoard(cluster, card) {
	const root = element("div", undefined, "vmf-cluster-fields");
	const descriptor = cardDefinition(card)?.subcards?.find(item => item.editor === "vmf-layout");
	root.append(element("div", descriptor?.label || "Message fields", "vmf-cluster-label"));
	cluster.append(root);
	const targets = vmfMappingTargets(card);
	const attached = new Map();
	const orphaned = [];
	for (const mapping of vmfMappings(card)) {
		const node = mappingTarget(mapping, targets);
		if (!node) orphaned.push(mapping);
		else {
			if (!attached.has(node)) attached.set(node, []);
			attached.get(node).push(mapping);
		}
	}
	const renderElement = (parent, node) => {
		const kind = vmfElementKind(node);
		const name = vmfElementName(node);
		const key = typeof node?.key === "string" ? node.key : "";
		const cardTitle = kind === "field" && key ? key : [name, key].filter(Boolean).join(" · ");
		const tile = element("section", undefined, "board-subcard vmf-subcard");
		tile.dataset.vmfKind = kind;
		if (key) tile.dataset.vmfKey = key;
		tile.setAttribute("aria-label", cardTitle);
		tile.dataset.selected = selected === card.id && panelMode === "vmf-element" &&
			node === selectedVmfElement;
		const header = button("", () => selectVmfElement(card, node),
			`Configure ${[vmfElementName(node, true), key].filter(Boolean).join(" ")}`);
		header.className = "vmf-subcard-heading";
		header.append(element("b", cardTitle));
		if (kind === "field") {
			const width = (node.type === "bool" ? 1 : node.number_of_bits);
			const bits = width === undefined ? "" : ` · ${JSON.stringify(width)} bits`;
			header.append(element("small", `${node.type || "unsigned"}${bits}`));
		} else if (kind === "repeat" || kind === "recurrence") {
			const rule = node[kind];
			const summary = rule?.count !== undefined ? `Count ${JSON.stringify(rule.count)}` :
				rule?.maximum !== undefined ? [rule.count_from, `Max ${JSON.stringify(rule.maximum)}`]
					.filter(Boolean).join(" · ") : "";
			if (summary) header.append(element("small", summary));
		}
		tile.append(header);
		for (const mapping of attached.get(node) || []) tile.append(boardMapping(card, node, mapping));
		if (kind === "field" && !attached.has(node))
			tile.append(element("span", `value · ${vmfFieldType(node)} · unbound`, "port"));
		const children = vmfChildren(node);
		if (children.length) {
			const group = element("div", undefined, "vmf-board-children");
			for (const [container, child] of children) renderElement(group, container[child]);
			tile.append(group);
		}
		parent.append(tile);
	};
	const elements = card.settings?.elements;
	if (!Array.isArray(elements) || !elements.length)
		root.append(element("small", "Add fields in the message settings."));
	if (Array.isArray(elements))
		for (const item of elements) renderElement(root, item);
	if (orphaned.length) {
		const repair = element("section", undefined, "board-subcard vmf-orphans");
		repair.append(element("b", "Mappings to resolve"));
		for (const mapping of orphaned) repair.append(boardMapping(card, undefined, mapping));
		root.append(repair);
	}
}

function vmfLayoutFor(card, owner) {
	if (owner) return owner.settings?.elements;
	const binding = card.inputs?.layout;
	const producer = binding?.node ? cardById(binding.node) : undefined;
	if (producer?.action === "vmf.layout") return producer.settings?.elements;
	const literal = binding?.type === "layout" ? binding : producer?.inputs?.value;
	if (literal?.type === "layout") return literal.value?.messages?.[0]?.elements;
	if (binding) return undefined;
	const layouts = nodes().filter(node => node.action === "vmf.layout");
	return layouts.length === 1 ? layouts[0].settings?.elements : undefined;
}

function vmfAddressChoices(card, owner) {
	const kind = card.action === "vmf.group-presence" ? "optional" :
		card.action === "vmf.repeat-count" ? "recurrence" : "field";
	const type = ["vmf.field", "vmf.select-field"].includes(card.action) ? card.settings.type :
		card.action.split(".").pop();
	return vmfLayoutEntries(vmfLayoutFor(card, owner)).filter(({node, kind: entry}) => {
		if (entry !== kind || typeof node.key !== "string" || !node.key) return false;
		if (kind !== "field") return true;
		return !type || type === vmfFieldType(node);
	});
}

function vmfAddressCard(card) {
	return card?.action && (card.action === "vmf.field" || card.action.startsWith("vmf.field.") ||
		card.action.startsWith("vmf.fields.") ||
		["vmf.group-presence", "vmf.repeat-count", "vmf.select-field"].includes(card.action));
}

function vmfOccurrenceLevels(card, owner) {
	return vmfAddressChoices(card, owner).find(({node}) => node.key === card.settings.key)?.levels;
}

function suggestedText(parent, label, key, value, change, choices) {
	const input = field(parent, label, key, "text", value, change);
	const list = element("datalist");
	list.id = "suggestions-" + key;
	input.setAttribute("list", list.id);
	const refresh = () => {
		list.replaceChildren();
		for (const name of choices()) {
			const option = element("option");
			option.value = name;
			list.append(option);
		}
	};
	input.addEventListener("focus", refresh);
	refresh();
	parent.append(list);
	return input;
}

function vmfDependencyChoices(card, consumer) {
	const entries = vmfLayoutEntries(card.settings.elements);
	const use = entries.findIndex(entry => entry.node === consumer);
	if (use < 0) return [];
	const {ancestors} = entries[use];
	return entries.slice(0, use).filter(entry => entry.kind === "field" &&
		entry.node.key && !entry.node.when && !entry.node.scale &&
		["unsigned", "bool", "enum"].includes(entry.node.type || "unsigned") &&
		entry.ancestors.every((scope, i) => scope === ancestors[i]))
		.map(({node}) => node.key);
}

function addSetting(form, card, setting, owner) {
	const key = setting.name;
	const value = card.settings[key];
	const change = next => {
		setEntry(card.settings, key, next);
		if (card.action === "core.comment" && key === "text") board();
	};
	if (key === "pipeline" && optionalMapLabels.has(card.action)) {
		const actual = bindingType(card.inputs?.value);
		const choices = [["", "Choose a pipeline"]];
		for (const [name, pipeline] of Object.entries(pipelines())) {
			const signature = optionalMapPorts(card.action, pipeline);
			if (!signature || (actual && !/[$?]/.test(actual) && !matches(signature.input, actual)) ||
				(view.kind === "pipeline" && reachesPipeline(name, view.name))) continue;
			choices.push([name, name]);
		}
		if (choices.length === 1) choices[0][1] = "No compatible pipelines";
		if (value && !choices.some(([name]) => name === value))
			choices.push([value, `Incompatible pipeline · ${value}`]);
		picker(form, key, choices, value || "", next => {
			change(next || undefined); edit(); render();
		});
		return;
	}
	if (setting.type === "bool") {
		booleanField(form, key, value, change, !setting.required);
		return;
	}
	if (key === "precedence" && card.action === "vmf.header") {
		const meanings = [["routine", "Routine"], ["priority", "Priority"], ["immediate", "Immediate"],
			["flash", "Flash"], ["emergency-command", "Emergency command (B/C)"],
			["flash-override", "Flash override (D/D1)"], ["critic-ecp", "CRITIC/ECP (D/D1)"]];
		const placeholder = Object.hasOwn(card.settings, "raw_precedence") ?
			"Use raw wire code" : "Routine (default)";
		picker(form, key, [["", placeholder], ...meanings], value || "", next => {
			setEntry(card.settings, key, next || undefined);
			delete card.settings.raw_precedence;
			drafts.delete(draftKey(card.id + ".settings.raw_precedence"));
			edit();
			render();
		});
		return;
	}
	if (key === "field" && card.action === "record.get") {
		const keys = Object.keys(members(card.settings.type) || {});
		picker(form, key, [["", "Choose a field"], ...keys.map(name => [name, name])],
			value || "", next => { setEntry(card.settings, key, next || undefined); edit(); render(); });
		return;
	}
	if (key === "type") {
		if (arithmeticActions.has(card.action) || card.action === integerRoundAction) {
			const types = card.action === integerRoundAction ?
				Object.keys(integerBounds) : primitiveTypes.filter(numericType);
			const choices = types.map(type => [type, type]);
			picker(form, key, choices, value || "", next => { change(next); edit(); render(); });
			return;
		}
		const recordOnly = card.action === "record.make" || card.action === "record.get";
		const vmfField = card.action === "vmf.select-field" || card.action === "vmf.field";
		const types = recordOnly ? Object.keys(records()).map(name => `record<${name}>`) :
			vmfField ? primitiveTypes.filter(type => type !== "f64") : typeChoices(value);

		picker(form, key, [["", "Choose a type"], ...types.map(type => [type, type])], value || "",
			next => {
				setEntry(card.settings, key, next || undefined);
				if (card.action === "record.get") delete card.settings.field;
				edit(); render();
			});
		if (!recordOnly && !vmfField)
			typeEditor(form, key, value, next => supportedType(next, types), next => {
				setEntry(card.settings, key, next); edit(); render();
			});
		return;
	}
	if (key === "protocol" || key === "profile") {
		const extended = ["vmf.inspect-envelope", "vmf.decode-pdu"].includes(card.action);
		const choices = key === "protocol" ? ["xml-only", "protobuf-only", "negotiated"] :
			extended ? ["B", "C", "D", "D1"] : ["C", "D"];
		picker(form, key, [["", "Choose"], ...choices.map(type => [type, type])], value || "",
			next => { setEntry(card.settings, key, next || undefined); edit(); });
		return;
	}
	const draft = draftKey(mappingDraftName(card, owner) + ".settings." + key);
	if (key === "key" && vmfAddressCard(card)) {
		suggestedText(form, key, draft, value, change,
			() => vmfAddressChoices(card, owner).map(({node}) => node.key));
		return;
	}
	if (key === "raw_precedence" && card.action === "vmf.header") {
		field(form, key, draft, setting.type, value, next => {
			change(next);
			if (next !== undefined) delete card.settings.precedence;
			const pick = form.querySelector("select[aria-label=precedence]");
			pick.value = card.settings.precedence || "";
			pick.options[0].textContent = next !== undefined ?
				"Use raw wire code" : "Routine (default)";
		}, false).max = "7";
		return;
	}
	if (key === "occurrence" && setting.type === "u64[]") {
		occurrenceInput(form, key, draft, value, next => {
			change(next);
			if (owner) board();
		}, vmfAddressCard(card) ? vmfOccurrenceLevels(card, owner) : []);
		return;
	}
	const input = field(form, key, draft, setting.type, value, change, false,
		card.action === "core.comment" && key === "text");
	if (card.action === "multicast.receive" && key === "interface")
		input.placeholder = "Automatic, IPv4 address, or name";
	if (card.action === "udp.send" && key === "interface")
		input.placeholder = "Local IPv4 address (multicast)";
}

function defaultLiteral(type) {
	if (listParts(type)) return [];
	const nested = composite(type);
	if (nested?.kind === "optional") return {none: true};
	if (nested?.kind === "tuple") return nested.parts.map(defaultLiteral);
	if (type === "i64" || type === "u64" || type === "f64") return 0;
	if (type === "bool") return false;
	if (type === "bits") return {hex: "", count: 0};
	if (moduleTypes.get(type) === "json") return null;
	return "";
}

// Sources publish separate root events. A child producer starts a new domain
// whose outputs may only travel together with other values in that domain.
function activation(card, cache, visiting = new Set()) {
	if (!card || visiting.has(card)) return undefined;
	if (cache.has(card)) return cache.get(card);
	const def = cardDefinition(card);
	if (!def || def.startup || vmfMappings(card).length) return undefined;
	const roots = new Set();
	let domain;
	visiting.add(card);
	if (def.source) roots.add(card.id);
	else for (const binding of Object.values(card.inputs || {})) {
		const source = cardById(binding?.node);
		if (!source || cardDefinition(source)?.startup) continue;
		const upstream = activation(source, cache, visiting);
		if (!upstream || (domain !== undefined && upstream.domain !== domain)) {
			visiting.delete(card);
			return undefined;
		}
		domain = upstream.domain;
		for (const root of upstream.roots) roots.add(root);
	}
	visiting.delete(card);
	const result = {roots, domain: def.producer && !def.source ? card.id : domain ?? null};
	cache.set(card, result);
	return result;
}

function compatibleEvents(card, port, expected) {
	if (!card || view.kind === "pipeline") return () => true;
	const cache = new Map();
	const mayBeMissing = (port, type, actual) => {
		if (/^\$[A-Z]$/.test(type)) type = actual;
		return port.optional || !type || /[?$]/.test(type) || composite(type)?.kind === "optional";
	};
	const existing = [];
	for (const other of ports(card)) {
		if (other.name === port.name) continue;
		const binding = card.inputs?.[other.name];
		const event = activation(cardById(binding?.node), cache);
		if (event) existing.push({event, optional: mayBeMissing(other, concrete(other.type, card),
			bindingType(binding))});
	}
	const covers = (roots, others) => !roots.size || [...others].every(id => roots.has(id));
	return (source, actual) => {
		const event = activation(source, cache);
		if (!event) return true;
		const optional = mayBeMissing(port, expected, actual);
		return existing.every(other => other.event.domain === event.domain &&
			(optional || covers(event.roots, other.event.roots)) &&
			(other.optional || covers(other.event.roots, event.roots)));
	};
}

function bindingRow(container, port, binding, change, card, owner) {
	const row = element("div", undefined, "input-row");
	const type = concrete(port.type, card, port.name);
	const inferred = /\$[A-Z]/.test(type);
	const generic = exactLists() && /\[N?\]/.test(type);
	const key = draftKey(card ? mappingDraftName(card, owner) + ".inputs." + port.name :
		"clause." + port.name);
	row.append(element("h4", `${port.name} · ${type}${port.optional ? " · optional" : ""}`));
	const candidates = new Map(port.family ? [] : [["", ["Unbound", undefined]]]);
	if (port.allowAbsent) candidates.set("absent", ["Absent", {absent: true}]);
	if (inferred || type === "any" || type === "?" || supportedType(type, literalTypes()) || generic) {
		const initial = (generic ? type.replace(/\[N?\]/g, "[0]") : type === "any" || type === "?" ?
			"text" : type).replace(/\$[A-Z]/g, "text");
		candidates.set("literal", ["Typed literal", {type: initial}]);
	}
	const available = compatibleEvents(card, port, type);
	for (const source of nodes()) {
		const def = cardDefinition(source);
		if (source === card || source === owner ||
			(card && cardDefinition(card)?.startup && !def?.startup)) continue;
		for (const output of outputPorts(source)) {
			const actual = concrete(output.port.type, output.card);
			if (!available(source, actual)) continue;
			if (!matches(type, actual) && !(port.optional && matches(`optional<${type}>`, actual))) continue;
			const value = {node: source.id, output: output.port.name};
			const name = cardReference(source.id, customName(source));
			candidates.set(JSON.stringify(value), [`${name} → ${output.port.name} (${actual})`, value]);
		}
	}
	if (!card || !cardDefinition(card)?.startup) {
		for (const [name, variable] of variables()) {
			if ((variable.optional || acceptsAbsence(variable)) && !port.optional &&
				composite(type)?.kind !== "optional") continue;
			if (!matches(type, variable.type) && !(port.optional && matches(`optional<${type}>`, variable.type))) continue;
			const value = {var: name};
			candidates.set(JSON.stringify(value), [`Parameter ${name} (${variable.type})`, value]);
		}
	}
	let choice = "";
	if (binding?.var) choice = JSON.stringify({var: binding.var});
	else if (binding?.node) choice = JSON.stringify({node: binding.node, output: binding.output});
	else if (binding?.absent) choice = "absent";
	else if (typeof binding?.type === "string") {
		choice = "literal";
		if ((arithmeticActions.has(card?.action) ||
		integerRoundAction === card?.action) && binding.type !== type) {
			choice = "incompatible-literal";
			candidates.set(choice, [`Incompatible ${binding.type} literal · ${pretty(binding.value)}`, binding]);
		}
	}
	if (choice && !candidates.has(choice)) {
		const name = binding?.node ? ` · ${binding.node} → ${binding.output}` : "";
		candidates.set(choice, ["Incompatible binding" + name, binding]);
	}
	picker(row, `${port.name} binding`, [...candidates].map(([key, [label]]) => [key, label]),
		choice, next => {
			const value = candidates.get(next)[1];
			change(next === "literal" ? {type: value.type, value: defaultLiteral(value.type)} : value);
			drafts.delete(key);
			edit();
			render();
		});
	if (choice === "literal" && typeof binding?.type === "string") {
		if (type === "any" || generic || inferred) {
			const names = literalTypes();
			const types = exactLists() ? [...names, binding.type] :
				[...names, ...names.map(type => type + "[]"), binding.type];
			const setType = next => {
				binding.type = next;
				binding.value = defaultLiteral(next);
				drafts.delete(key);
				edit(); render();
			};
			if (!generic) picker(row, `${port.name} literal type`,
				[...new Set(types)].filter(value => matches(type, value)).map(type => [type, type]), binding.type, setType);
			typeEditor(row, `${port.name} literal type`, binding.type,
				next => supportedType(next, names) && matches(type, next), setType);
		}
		const changeLiteral = next => {
			if (port.name === "occurrence" && Array.isArray(next) && generic)
				binding.type = `u64[${next.length}]`;
			setEntry(binding, "value", next);
			if (owner || card?.action === "core.constant") board();
		};
		if (port.name === "occurrence" && listParts(binding.type)?.[1] === "u64" &&
			vmfAddressCard(card))
			occurrenceInput(row, `${port.name} literal`, key, binding.value, changeLiteral,
				vmfOccurrenceLevels(card, owner));
		else
			field(row, `${port.name} literal`, key, binding.type, binding.value, changeLiteral);
	}
	container.append(row);
	return row;
}

function bindRow(container, card, port, owner) {
	const row = bindingRow(container, port, owns(card.inputs, port.name),
		value => setEntry(card.inputs, port.name, value), card, owner);
	if (port.family) row.append(button("Remove input", () => {
		const current = ports(card).filter(item => item.family === port.family);
		const remaining = current.filter(item => item.name !== port.name).map(item => card.inputs[item.name]);
		for (const item of current) {
			delete card.inputs[item.name];
			drafts.delete(draftKey(mappingDraftName(card, owner) + ".inputs." + item.name));
		}
		remaining.forEach((value, index) => { card.inputs[`${port.family}.${index}`] = value; });
		edit(); render();
	}, `Remove ${port.name}`));
}

function changeVmfStructure(card, change) {
	const before = vmfBoardCard(card) ? vmfMappingTargets(card) : new Map();
	change();
	if (vmfBoardCard(card)) {
		const remaining = new Set(vmfLayoutEntries(card.settings.elements).map(entry => entry.node));
		for (const mapping of vmfMappings(card)) {
			const old = before.get(mapping.settings?.key)?.node;
			if (old && !remaining.has(old)) delete mapping.settings.key;
		}
	}
	edit();
	render();
}

function vmfKeyEditor(card, node) {
	const key = node.key;
	const entries = vmfLayoutEntries(card.settings.elements);
	const unique = typeof key === "string" && key &&
		entries.filter(entry => entry.node.key === key).length === 1;
	const mappings = unique && vmfBoardCard(card) ? vmfMappings(card)
		.filter(mapping => mapping.settings?.key === key) : [];
	const references = [];
	if (unique && vmfBoardCard(card)) {
		for (const {node: current} of entries) {
			if (current.length_from === key) references.push([current, "length_from"]);
			if (current.repeat?.count_from === key) references.push([current.repeat, "count_from"]);
			for (const terms of [current.when?.all, current.when?.any])
				if (Array.isArray(terms))
					for (const term of terms) if (term?.field === key) references.push([term, "field"]);
		}
	}
	return next => {
		setEntry(node, "key", next || undefined);
		for (const mapping of mappings) setEntry(mapping.settings, "key", next || undefined);
		for (const [target, property] of references) target[property] = next;
		if (vmfBoardCard(card)) board();
	};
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
		const wrap = next => {
			clearDrafts();
			changeVmfStructure(card, () => { values[index] = next; });
		};
		const move = offset => {
			const other = index + offset;
			clearDrafts();
			[values[index], values[other]] = [values[other], values[index]];
			edit(); render();
		};
		head.append(element("span", `Element ${index + 1}`));
		if (index) head.append(button("↑", () => move(-1), "Move element up"));
		if (index < values.length - 1) head.append(button("↓", () => move(1), "Move element down"));
		head.append(button("Remove", () => {
			clearDrafts();
			changeVmfStructure(card, () => { values.splice(index, 1); });
		}, "Remove element"));
		row.append(head);
		const options = element("div", undefined, "layout-tools");
		options.append(button("Wrap optional", () => wrap({optional: value})),
			button("Wrap fixed repeat", () => wrap({repeat: {count: 1, body: value}})),
			button("Wrap counted repeat", () => wrap({repeat: {count_from: "", maximum: 1, body: value}})),
			button("Wrap indicator recurrence", () => wrap({recurrence: {maximum: 1, body: value}})));
		row.append(options);
		layoutElement(row, card, value, id, wrap);
		parent.append(row);
	});
}

function layoutElement(parent, card, value, path, replace, showChildren = true) {
	const body = element("div", undefined, "element-body");
	parent.append(body);
	if (Array.isArray(value)) {
		body.append(element("h4", "Group"));
		if (showChildren) layoutFields(body, card, value, path + ".group");
		return;
	}
	if (!value || typeof value !== "object") {
		field(body, "Element JSON", path, "json", value, replace);
		return;
	}
	if (Object.hasOwn(value, "optional")) {
		body.append(element("h4", "Optional"),
			button("Unwrap optional", () => replace(value.optional)));
		const optional = value.optional;
		if (Array.isArray(optional) || Object.hasOwn(value, "key") ||
			(optional && typeof optional === "object" &&
			["repeat", "recurrence", "optional"].some(key => Object.hasOwn(optional, key))))
			field(body, "Group key", path + ".key", "text", value.key,
				vmfKeyEditor(card, value));
		if (showChildren) layoutElement(body, card, value.optional, path + ".optional",
			next => changeVmfStructure(card, () => { value.optional = next; }));
		return;
	}
	const wrapper = value.recurrence && typeof value.recurrence === "object" ?
		"recurrence" : "repeat";
	const repeat = value[wrapper];
	if (repeat && typeof repeat === "object") {
		const recurrence = wrapper === "recurrence";
		const title = recurrence ? "Indicator recurrence" : "Repeat";
		body.append(element("h4", title),
			button(recurrence ? "Unwrap recurrence" : "Unwrap repeat", () => replace(repeat.body)));
		field(body, "Repeat key", path + ".key", "text", value.key,
			vmfKeyEditor(card, value));
		const fixed = Object.hasOwn(repeat, "count");
		const keys = recurrence ? ["maximum"] : fixed ? ["count"] :
			["count_from", "maximum", "minimum", "bias"];
		for (const key of keys) {
			if (key === "count_from") {
				suggestedText(body, key, path + "." + wrapper + "." + key, repeat[key],
					next => setEntry(repeat, key, next || undefined),
					() => vmfDependencyChoices(card, value));
				continue;
			}
			field(body, key, path + "." + wrapper + "." + key,
				key === "bias" ? "i64" : "u64",
				repeat[key], next => {
					setEntry(repeat, key, next);
					if (vmfBoardCard(card)) board();
				});
		}
		if (showChildren) layoutElement(body, card, repeat.body, path + "." + wrapper + ".body",
			next => changeVmfStructure(card, () => { repeat.body = next; }));
		return;
	}
	if (Object.hasOwn(value, "recurrence") || Object.hasOwn(value, "repeat")) {
		field(body, "Element JSON", path, "json", value, replace);
		return;
	}
	const types = ["unsigned", "bool", "twos_complement", "ones_complement", "sign_magnitude",
		"enum", "bits", "octets", "text", "literal"];
	field(body, "Field key", path + ".key", "text", value.key, vmfKeyEditor(card, value));
	const variableTypes = ["text", "bits", "octets"];
	const literalEncodings = ["default", "ascii_7"];
	picker(body, "Wire type", types.map(type => [type, type]), value.type || "unsigned",
		next => {
			value.type = next;
			if (next === "bool") {
				value.number_of_bits = 1;
				drafts.delete(path + ".number_of_bits");
			}
			if (next !== "text" && (next !== "literal" || !literalEncodings.includes(value.text_encoding)))
				delete value.text_encoding;
			if (!variableTypes.includes(next)) {
				delete value.length_from;
				delete value.length_bias;
				drafts.delete(path + ".length_bias");
			}
			edit();
			render();
		});
	const width = field(body, "Width in bits", path + ".number_of_bits", "u64", value.number_of_bits,
		next => {
			setEntry(value, "number_of_bits", next);
			if (vmfBoardCard(card)) board();
		});
	const textStep = () => value.text_encoding && !literalEncodings.includes(value.text_encoding) ? "8" : "7";
	if (value.type === "text" || value.type === "literal") {
		const encodings = value.type === "literal" ? literalEncodings :
			[...literalEncodings, "ascii_8", "latin_1", "utf_8"];
		width.step = textStep();
		picker(body, "Text encoding", encodings.map(type => [type, type]),
			value.text_encoding || "default", next => {
				value.text_encoding = next;
				width.step = textStep();
				edit();
			});
	} else if (value.type === "octets") width.step = "8";
	if (variableTypes.includes(value.type)) {
		const units = value.type === "text" ? "wire code units" : value.type;
		const key = suggestedText(body, "Length field key", path + ".length_from", value.length_from,
			next => {
				setEntry(value, "length_from", next || undefined);
				if (!next) delete value.length_bias;
				bias.disabled = !next;
				if (!next) bias.value = "";
			}, () => vmfDependencyChoices(card, value));
		key.setAttribute("aria-description", `Length in ${units}`);
		const bias = field(body, "Length bias", path + ".length_bias", "i64",
			value.length_bias, next => setEntry(value, "length_bias", next));
		bias.disabled = !value.length_from;
	}
}

function typeChoices(current) {
	const types = [...primitiveTypes, ...moduleTypes.keys()];
	if (isProject()) types.push(...Object.keys(records()).map(name => `record<${name}>`));
	if (!exactLists()) types.push(...types.map(type => type + "[]"));
	return [...new Set([...types, current])]
		.filter(type => type && type.length <= 1023);
}

function typeEditor(parent, label, type, accepts, choose) {
	const controls = element("div", undefined, "name-form");
	const input = labeled(controls, `${label} expression`, element("input"));
	input.maxLength = 1023;
	input.placeholder = "tuple<text,u64>, optional<text>, u64[4]";
	if (listParts(type) || composite(type)) input.value = type;
	const apply = () => {
		const next = input.value.trim();
		input.setCustomValidity(accepts(next) ? "" : "Enter a supported type expression.");
		if (input.reportValidity()) choose(next);
	};
	input.addEventListener("input", () => input.setCustomValidity(""));
	input.addEventListener("keydown", event => {
		if (event.key !== "Enter") return;
		event.preventDefault();
		apply();
	});
	controls.append(button("Apply type", apply, `Apply ${label} expression`));
	parent.append(controls);
}

function variables() {
	const clause = clauseHere();
	if (!clause) return new Map();
	const parameters = Object.entries(pipelineHere().inputs);
	const result = new Map(parameters);
	for (const [name, spec] of parameters) {
		const pattern = owns(clause.patterns, name);
		if (pattern?.tag === "present") result.set(name, {type: spec.type});
		const list = listParts(spec.type);
		if (pattern?.tag === "empty" && list?.[2] === "N")
			result.set(name, {type: `${list[1]}[0]`});
		if (pattern?.tag === "cons") {
			if (!list) continue;
			if (pattern.head) result.set(pattern.head, {type: list[1]});
			const length = list[2];
			const tail = length === "N" ? `${list[1]}[N-1]` :
				decimalInteger.test(length) && length !== "0" ? `${list[1]}[${BigInt(length) - 1n}]` : spec.type;
			if (pattern.tail) result.set(pattern.tail, {type: tail});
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
	project.hidden = !isProject();
	byId("action-title").hidden = byId("filter").hidden = !showActions;
	byId("scope-title").textContent = isProject() ?
		view.kind === "entry" ? `Entry · ${flow.entry.name}` :
			view.kind === "record" ? `Record · ${view.name}` : `Pipeline · ${view.name}` : "Flow";
	project.replaceChildren();
	clauses.replaceChildren();
	clauses.hidden = !pipeline;
	if (!isProject()) return;
	project.append(element("h2", "Project"),
		selectedButton(flow.entry.name, view.kind === "entry", () => selectScope("entry"),
			`Entry ${flow.entry.name}`),
		button("Edit entry name", () => selectScope("entry", undefined, 0, "entry")));
	if (exactLists()) project.append(button("Event queue", () => selectScope("entry", undefined, 0, "queue")));
	project.append(element("h3", "Pipelines"));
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

function chooseType(parent, label, type, choose, symbolic = false) {
	const update = next => { choose(next); edit(); render(); };
	picker(parent, label, typeChoices(type).map(value => [value, value]), type,
		update);
	typeEditor(parent, label, type,
		next => supportedType(next, typeChoices(undefined), symbolic), update);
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
			const decreases = exactLists() ? listParts(next)?.[2] === "N" : Boolean(listParts(next));
			if (!decreases && pipeline.decreases === name) delete pipeline.decreases;
		}, !acceptsAbsence(spec));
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
		.filter(([, spec]) => !acceptsAbsence(spec) &&
			(exactLists() ? listParts(spec.type)?.[2] === "N" : listParts(spec.type)))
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

function queueInspector(panel) {
	panel.append(element("h2", "Event queue"));
	for (const [name, label, initial] of [
		["event_queue_capacity", "Event queue capacity", 1],
		["buffer_pool_bytes", "Shared buffer capacity (bytes)", 8 * 1024 * 1024],
	]) {
		const input = field(panel, label, name, "u64", flow[name] ?? initial, next => {
			if (next === 0) throw Error("Expected a positive capacity");
			flow[name] = next;
		}, true);
		input.min = "1";
	}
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
	const list = listParts(spec.type);
	if (list) {
		if (list[2] === "0") return [["empty", "Empty array"]];
		if (decimalInteger.test(list[2])) return [["cons", "Head and tail"]];
		return [["empty", "Empty array"], ["cons", "Head and tail"]];
	}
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

function nextVmfOccurrence(card, key, action, levels) {
	const occupied = new Set(vmfMappings(card)
		.filter(mapping => mapping.settings?.key === key && mapping.action === action &&
			!mapping.inputs?.occurrence)
		.map(mapping => JSON.stringify(mapping.settings.occurrence)));
	const path = levels.map(() => 0);
	while (occupied.has(JSON.stringify(path))) {
		let i = path.length - 1;
		while (i >= 0 && BigInt(path[i] + 1) >= levels[i].maximum)
			path[i--] = 0;
		if (i < 0) break;
		path[i]++;
	}
	return path;
}

function addVmfMapping(card, entry, action, batch) {
	const mappings = card.subcards ||= [];
	if (mappings.length >= 63) return;
	let next = 1;
	while (mappings.some(mapping => mapping.id === `mapping-${next}`)) ++next;
	const settings = {key: entry.node.key};
	if (batch) settings.max_items = 1;
	else if (entry.levels.length)
		settings.occurrence = nextVmfOccurrence(card, settings.key, action, entry.levels);
	const mapping = {id: `mapping-${next}`, action, settings, inputs: {}};
	mappings.push(mapping);
	selectedVmfMapping = mapping;
	edit();
	render();
	byId("inspector").querySelector('[data-selected="true"] select')?.focus();
}

function vmfMappingInspector(parent, card, mapping, unresolved) {
	const row = element("section", undefined, "input-row vmf-mapping-editor");
	row.dataset.mapping = mapping.id;
	row.dataset.selected = selectedVmfMapping === mapping;
	const def = cardDefinition(mapping);
	row.append(element("h4", mappingCaption(mapping)), element("small", def?.label || mapping.action));
	mapping.settings ||= {};
	mapping.inputs ||= {};
	if (unresolved) {
		const targets = [...vmfMappingTargets(card)].filter(([, entry]) =>
			entry && vmfMappingChoices(entry.node, entry.levels).includes(mapping.action));
		const previous = mapping.settings.key;
		picker(row, "Target key", [["", previous ? `Choose a target for ${previous}` : "Choose a target"],
			...targets.map(([key]) => [key, key])], "", next => {
			const target = targets.find(([key]) => key === next)?.[1];
			if (!target) return;
			mapping.settings.key = next;
			edit(); selectVmfElement(card, target.node, mapping);
		});
	}
	for (const setting of def?.settings || [])
		if (setting.name !== "key") addSetting(row, mapping, setting, card);
	for (const port of mappingPorts(mapping)) bindRow(row, mapping, port, card);
	row.append(button("Remove mapping", () => {
		const mappings = vmfMappings(card);
		mappings.splice(mappings.indexOf(mapping), 1);
		clearDrafts(draftKey(mappingDraftName(mapping, card) + "."));
		if (selectedVmfMapping === mapping) selectedVmfMapping = undefined;
		edit(); render();
	}));
	parent.append(row);
}

function vmfSubcardInspector(panel, card) {
	const node = panelMode === "vmf-element" ? selectedVmfElement : undefined;
	const slot = node && vmfElementSlot(card, node);
	if (node && !slot) {
		panelMode = "card";
		return false;
	}
	const name = node ? [vmfElementName(node), node.key].filter(Boolean).join(" · ") :
		"Mappings to resolve";
	const heading = element("div", undefined, "config-heading");
	heading.append(element("h2", name), button("Back to message", () => {
		panelMode = "card";
		render();
	}));
	panel.append(heading, element("small", cardReference(card.id, customName(card))));
	const targets = vmfMappingTargets(card);
	if (slot) {
		layoutElement(panel, card, node, slot.path, next =>
			changeVmfStructure(card, () => { slot.parent[slot.key] = next; }), false);
		const entry = targets.get(node.key);
		const choices = entry?.node === node ? vmfMappingChoices(node, entry.levels) : [];
		if (choices.length) {
			panel.append(element("h3", "Inputs"));
			const add = element("div", undefined, "layout-tools");
			for (const action of choices) {
				const batch = action.startsWith("vmf.fields.");
				const control = button(batch ? "Add batch" : "Add mapping", () =>
					addVmfMapping(card, entry, action, batch));
				control.disabled = vmfMappings(card).length >= 63;
				add.append(control);
			}
			panel.append(add);
		} else if (vmfElementKind(node) === "field" && !node.key) {
			panel.append(element("p", "Set a field key to add mappings."));
		}
	}
	for (const mapping of vmfMappings(card))
		if (mappingTarget(mapping, targets) === node)
			vmfMappingInspector(panel, card, mapping, !node);
	return true;
}

function formSubcardInspector(panel, card, descriptor) {
	const heading = element("div", undefined, "config-heading");
	heading.append(element("h2", descriptor.label), button("Back to card", () => {
		panelMode = "card";
		render();
	}));
	panel.append(heading, element("small", cardReference(card.id, customName(card))));
	card.settings ||= {};
	card.inputs ||= {};
	const settings = cardDefinition(card)?.settings || [];
	for (const name of descriptor.settings) {
		const setting = settings.find(item => item.name === name);
		if (setting) addSetting(panel, card, setting);
	}
	cardInputForm(panel, card, name => descriptor.inputs.includes(name));
}

function latticeOutputActions() {
	return [...actions.values()].filter(action =>
		action.name.startsWith("lattice.get."));
}

function updateLatticeOutputReferences(card, previous, next) {
	const update = (inputs, name, binding) => {
		if (binding?.node !== card.id || binding.output !== previous) return;
		if (next) binding.output = next;
		else delete inputs[name];
	};
	for (const other of nodes()) {
		for (const [name, binding] of Object.entries(other.inputs || {}))
			update(other.inputs, name, binding);
		for (const mapping of vmfMappings(other))
			for (const [name, binding] of Object.entries(mapping.inputs || {}))
				update(mapping.inputs, name, binding);
	}
	const clause = clauseHere();
	if (clause?.return)
		update(clause, "return", clause.return);
	for (const [name, binding] of Object.entries(clause?.tailcall?.inputs || {}))
		update(clause.tailcall.inputs, name, binding);
}

function addLatticeOutput(card) {
	const mappings = card.subcards ||= [];
	let number = 1;
	while (mappings.some(mapping => mapping.id === `field-${number}`)) ++number;
	const mapping = {id: `field-${number}`, action: "lattice.get.text",
		settings: {path: "entity.aliases.name"}};
	mappings.push(mapping);
	selectLatticeOutput(card, mapping);
	edit();
}

function latticeSubcardInspector(panel, card, mapping) {
	if (!latticeMappings(card).includes(mapping)) return false;
	const heading = element("div", undefined, "config-heading");
	heading.append(element("h2", "Lattice field output"),
		button("Back to Lattice", () => {
			panelMode = "card";
			render();
		}));
	panel.append(heading, element("small", cardReference(card.id, customName(card))));
	const actions = latticeOutputActions();
	const choices = actions.map(action => [action.name, action.label]);
	if (!choices.some(([name]) => name === mapping.action))
		choices.push([mapping.action, `Incompatible action · ${mapping.action}`]);
	picker(panel, "Field type", choices, mapping.action, next => {
		mapping.action = next;
		edit();
		render();
	});
	const draft = draftKey(mappingDraftName(mapping, card) + ".id");
	const output = field(panel, "Output name", draft, "text", mapping.id,
		next => {
			const name = next || "";
			if (name === mapping.id) return;
			updateLatticeOutputReferences(card, mapping.id, name);
			mapping.id = name;
			board();
		});
	output.maxLength = 63;
	output.pattern = "[^.]+";
	mapping.settings ||= {};
	const def = cardDefinition(mapping);
	if (def?.settings?.length) {
		panel.append(element("h3", "Field settings"));
		const settings = element("form");
		settings.addEventListener("submit", event => event.preventDefault());
		for (const setting of def.settings) addSetting(settings, mapping,
			setting, card);
		panel.append(settings);
	}
	panel.append(button("Remove output", () => {
		updateLatticeOutputReferences(card, mapping.id, undefined);
		const mappings = latticeMappings(card);
		mappings.splice(mappings.indexOf(mapping), 1);
		clearDrafts(draftKey(mappingDraftName(mapping, card) + "."));
		if (selectedLatticeOutput === mapping)
			selectedLatticeOutput = undefined;
		panelMode = "card";
		edit();
		render();
	}));
	return true;
}

function cardInputForm(panel, card, include) {
	const defs = (cardDefinition(card)?.inputs || []).filter(port => include(port.name));
	if (!defs.length) return;
	panel.append(element("h3", "Inputs"));
	const form = element("form");
	form.addEventListener("submit", event => event.preventDefault());
	for (const port of ports(card))
		if (include(port.family || port.name)) bindRow(form, card, port);
	for (const port of defs.filter(port => port.indexed)) {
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

function inspector() {
	const panel = byId("inspector");
	const card = cardById(selected);
	panel.replaceChildren();
	if (isProject() && view.kind === "entry" && panelMode === "entry") return entryInspector(panel);
	if (exactLists() && view.kind === "entry" && panelMode === "queue") return queueInspector(panel);
	if (isProject() && view.kind === "record") return recordInspector(panel);
	if (isProject() && view.kind === "pipeline") {
		if (panelMode === "signature" || !clauseHere()) return signatureInspector(panel);
		if (panelMode === "clause" || !card) return clauseInspector(panel);
	}
	if (!card) {
		panel.append(element("h2", "Card configuration"), element("p", "Select a card to edit its settings and connections."));
		return;
	}
	if (vmfBoardCard(card) && ["vmf-element", "vmf-orphans"].includes(panelMode) &&
		vmfSubcardInspector(panel, card)) return;
	if (latticeBoardCard(card) && panelMode === "lattice-subcard" &&
		latticeSubcardInspector(panel, card, selectedLatticeOutput)) return;
	const forms = formSubcards(card);
	const activeForm = panelMode === "form-subcard" && forms.find(form => form.id === selectedForm);
	if (activeForm) return formSubcardInspector(panel, card, activeForm);
	const heading = element("div", undefined, "config-heading");
	const def = cardDefinition(card);
	const actionName = def?.label || cardAction(card);
	heading.append(element("h2", actionName), button("Delete card", () => {
		graph().nodes = nodes().filter(node => node !== card);
		for (const other of nodes()) {
			for (const child of [other, ...vmfMappings(other)])
				for (const [name, binding] of Object.entries(child.inputs || {}))
					if (binding?.node === card.id) delete child.inputs[name];
		}
		const clause = clauseHere();
		if (clause?.return?.node === card.id) delete clause.return;
		for (const [name, binding] of Object.entries(clause?.tailcall?.inputs || {}))
			if (binding?.node === card.id) delete clause.tailcall.inputs[name];
		clearDrafts(draftKey(card.id + "."));
		for (const child of vmfMappings(card))
			clearDrafts(draftKey(mappingDraftName(child, card) + "."));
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
	const layoutEditor = card.action === "vmf.layout" || vmfBoardCard(card);
	const childSettings = new Set(forms.flatMap(form => form.settings));
	const visibleSettings = def.settings.filter(setting => !childSettings.has(setting.name) &&
		!(layoutEditor && setting.name === "elements"));
	if (visibleSettings.length) {
		panel.append(element("h3", "Settings"));
		const settings = element("form");
		settings.addEventListener("submit", event => event.preventDefault());
		for (const setting of visibleSettings) addSetting(settings, card, setting);
		panel.append(settings);
	}
	if (layoutEditor) {
		panel.append(element("h3", "Wire order"));
		if (!Array.isArray(card.settings.elements)) {
			field(panel, "Elements JSON", draftKey(card.id + ".elements"), "json", card.settings.elements,
				next => { card.settings.elements = next; });
			panel.append(button("Refresh layout", render));
		} else layoutFields(panel, card, card.settings.elements, draftKey(card.id + ".elements"));
	}
	if (latticeBoardCard(card)) {
		panel.append(element("h3", "Subscribed field outputs"));
		const add = button("Add output", () => addLatticeOutput(card));
		add.disabled = latticeMappings(card).length >= 63;
		panel.append(add);
	}
	const childInputs = new Set(forms.flatMap(form => form.inputs));
	cardInputForm(panel, card, name => !childInputs.has(name));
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
const mappingAction = name => typeof name === "string" &&
	(/^vmf\.fields?\.(bool|u64|i64|text|bits|octets)$/.test(name) ||
		["vmf.group-presence", "vmf.repeat-count"].includes(name));
const validSubcards = list => Array.isArray(list) && list.length <= 63 &&
	list.every(card => typeof card?.id === "string" && card.id && mappingAction(card.action) &&
		["settings", "inputs"].every(key => card[key] === undefined || dictionary(card[key]))) &&
	new Set(list.map(card => card.id)).size === list.length;
const latticeOutputAction = name => typeof name === "string" &&
	/^lattice\.get\.(bool|i64|u64|enum|f64|text|bytes|message)$/.test(name);
const validLatticeSubcards = list => Array.isArray(list) && list.length <= 63 &&
	list.every(card => typeof card?.id === "string" && card.id &&
		latticeOutputAction(card.action) && dictionary(card.settings) &&
		card.inputs === undefined) &&
	new Set(list.map(card => card.id)).size === list.length;
const validNodes = (list, project, mapped = false) => Array.isArray(list) && list.length <= 256 &&
	list.every(card => typeof card?.id === "string" &&
		(typeof card.action === "string" || (project && typeof card.call === "string")) &&
		["settings", "inputs"].every(key => card[key] === undefined || dictionary(card[key])) &&
		(card.action !== "vmf.message" || mapped) &&
		(card.subcards === undefined || (mapped && card.action === "vmf.message" &&
			validSubcards(card.subcards)) || (card.action === "lattice.entity.stream" &&
			validLatticeSubcards(card.subcards))));

function validProject(value) {
	const mapped = value.format === "stream-pipeline/3";
	const typedDictionary = map => dictionary(map) && Object.values(map)
		.every(value => typeof value?.type === "string");
	return typeof value.entry?.name === "string" && validNodes(value.entry.nodes, true, mapped) &&
		dictionary(value.records) && Object.values(value.records).every(typedDictionary) &&
		dictionary(value.pipelines) && Object.values(value.pipelines).every(define =>
			typedDictionary(define?.inputs) && typeof define.result?.type === "string" &&
			Array.isArray(define.clauses) && define.clauses.every(clause =>
				validNodes(clause?.nodes, true, mapped) &&
				(clause.patterns === undefined || dictionary(clause.patterns)) &&
				(clause.tailcall === undefined || dictionary(clause.tailcall))));
}

function openFlow(value) {
	if (!(value?.format === "stream-pipeline/1" && validNodes(value.nodes, false)) &&
		!(["stream-pipeline/2", "stream-pipeline/3"].includes(value?.format) && validProject(value)))
		throw Error("Expected a stream-pipeline flow or project");
	flow = value;
	drafts.clear();
	selectedVmfElement = selectedVmfMapping = selectedLatticeOutput = undefined;
	view = {kind: "entry"};
	panelMode = "card";
	selected = nodes()[0]?.id;
	render();
}

function flowText() {
	if (drafts.size) throw Error("Complete the highlighted values first");
	return pretty(flow) + "\n";
}

function showMemoryEstimate(result, snapshot) {
	if (drafts.size || snapshot !== pretty(flow) + "\n") return;
	const estimate = byId("memory-estimate");
	const buffer = result.buffer_pool_bytes;
	const detail = buffer ? `, including ${buffer.toLocaleString()} bytes of shared buffer` : "";
	estimate.textContent = `Pipeline memory pool: ${result.memory_bytes.toLocaleString()} bytes${detail} (excludes SDK heap)`;
	estimate.hidden = false;
}

async function init() {
	flow = empty();
	const [catalog, types] = await Promise.all([api("catalog"), api("types")]);
	for (const action of catalog) {
		for (const port of action.outputs)
			if (port.optional) port.type = `optional<${port.type}>`;
		actions.set(action.name, action);
	}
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
	runClick("validate", async () => {
		const snapshot = flowText();
		byId("memory-estimate").hidden = true;
		const result = await api("validate", "POST", snapshot);
		showMemoryEstimate(result, snapshot);
		notice(result.message);
	});
	runClick("save", async () => {
		const snapshot = flowText();
		const result = await api("flow", "POST", snapshot);
		showMemoryEstimate(result, snapshot);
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
