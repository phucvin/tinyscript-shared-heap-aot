const STATE_CLEAN = 0;
const STATE_CHECK = 1;
const STATE_DIRTY = 2;

interface SourceNode {
  version: number;
  subs: ConsumerNode[];
  updateIfNecessary(): void;
}

interface ConsumerNode {
  state: number;
  deps: SourceNode[];
  depVersions: number[];
  mark(nextState: number): void;
}

let activeConsumer: ConsumerNode | null = null;
let batchDepth = 0;
let flushing = false;
const pendingEffects: EffectNode[] = [];
const sharedRegistry: { [key: string]: Signal<any> } = {};

function sameValue(a: any, b: any): boolean {
  return a === b || (a !== a && b !== b);
}

function track(source: SourceNode): void {
  const consumer = activeConsumer;
  if (consumer === null) return;
  const deps = consumer.deps;
  for (let i = 0; i < deps.length; i++) {
    if (deps[i] === source) {
      consumer.depVersions[i] = source.version;
      return;
    }
  }
  deps.push(source);
  consumer.depVersions.push(source.version);
  source.subs.push(consumer);
}

function detachDeps(consumer: ConsumerNode): void {
  const deps = consumer.deps;
  for (let i = 0; i < deps.length; i++) {
    const subs = deps[i].subs;
    const idx = subs.indexOf(consumer);
    if (idx !== -1) subs.splice(idx, 1);
  }
  consumer.deps = [];
  consumer.depVersions = [];
}

function flushEffects(): void {
  if (flushing || batchDepth > 0) return;
  flushing = true;
  try {
    while (pendingEffects.length > 0) {
      const eff = pendingEffects.shift()!;
      eff.queued = false;
      eff.runIfNecessary();
    }
  } finally {
    flushing = false;
  }
}

export class Signal<T> implements SourceNode {
  version: number = 0;
  subs: ConsumerNode[] = [];
  private _value: T;

  constructor(initial: T) {
    this._value = initial;
  }

  updateIfNecessary(): void {}

  get(): T {
    track(this);
    return this._value;
  }

  peek(): T {
    return this._value;
  }

  set(next: T): void {
    if (sameValue(this._value, next)) return;
    this._value = next;
    this.version++;
    const subs = this.subs.slice();
    for (let i = 0; i < subs.length; i++) {
      subs[i].mark(STATE_DIRTY);
    }
    if (batchDepth === 0) {
      flushEffects();
    }
  }
}

export class Computed<T> implements SourceNode, ConsumerNode {
  version: number = 0;
  subs: ConsumerNode[] = [];
  state: number = STATE_DIRTY;
  deps: SourceNode[] = [];
  depVersions: number[] = [];
  private _fn: () => T;
  private _value: T = undefined as any;
  private _hasValue: boolean = false;

  constructor(fn: () => T) {
    this._fn = fn;
  }

  mark(nextState: number): void {
    if (this.state < nextState) {
      this.state = nextState;
      const subs = this.subs;
      for (let i = 0; i < subs.length; i++) {
        subs[i].mark(STATE_CHECK);
      }
    }
  }

  updateIfNecessary(): void {
    if (this.state === STATE_CLEAN) return;

    if (this.state === STATE_CHECK) {
      const deps = this.deps;
      const versions = this.depVersions;
      for (let i = 0; i < deps.length; i++) {
        const dep = deps[i];
        dep.updateIfNecessary();
        if (dep.version !== versions[i]) {
          this.state = STATE_DIRTY;
          break;
        }
      }
      if (this.state === STATE_CHECK) {
        this.state = STATE_CLEAN;
        return;
      }
    }

    detachDeps(this);
    const prev = activeConsumer;
    activeConsumer = this;
    let nextValue: T;
    try {
      nextValue = this._fn();
    } finally {
      activeConsumer = prev;
    }
    this.state = STATE_CLEAN;
    if (!this._hasValue || !sameValue(this._value, nextValue)) {
      this._value = nextValue;
      this._hasValue = true;
      this.version++;
    }
  }

  get(): T {
    this.updateIfNecessary();
    track(this);
    return this._value;
  }

  peek(): T {
    this.updateIfNecessary();
    return this._value;
  }
}

class EffectNode implements ConsumerNode {
  state: number = STATE_DIRTY;
  deps: SourceNode[] = [];
  depVersions: number[] = [];
  queued: boolean = false;
  disposed: boolean = false;
  private _fn: () => any;
  private _cleanup: (() => void) | null = null;

  constructor(fn: () => any) {
    this._fn = fn;
  }

  mark(nextState: number): void {
    if (this.disposed) return;
    if (this.state < nextState) {
      this.state = nextState;
    }
    if (!this.queued) {
      this.queued = true;
      pendingEffects.push(this);
    }
  }

  runIfNecessary(): void {
    if (this.disposed || this.state === STATE_CLEAN) return;

    if (this.state === STATE_CHECK) {
      const deps = this.deps;
      const versions = this.depVersions;
      for (let i = 0; i < deps.length; i++) {
        const dep = deps[i];
        dep.updateIfNecessary();
        if (dep.version !== versions[i]) {
          this.state = STATE_DIRTY;
          break;
        }
      }
      if (this.state === STATE_CHECK) {
        this.state = STATE_CLEAN;
        return;
      }
    }

    if (this._cleanup !== null) {
      const cleanup = this._cleanup;
      this._cleanup = null;
      cleanup();
    }

    detachDeps(this);
    this.state = STATE_CLEAN;
    const prev = activeConsumer;
    activeConsumer = this;
    let ret: any;
    try {
      ret = this._fn();
    } finally {
      activeConsumer = prev;
    }
    if (typeof ret === "function") {
      this._cleanup = ret;
    }
  }

  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    this.state = STATE_CLEAN;
    if (this._cleanup !== null) {
      const cleanup = this._cleanup;
      this._cleanup = null;
      cleanup();
    }
    detachDeps(this);
  }
}

export function signal<T>(initial: T): Signal<T> {
  return new Signal<T>(initial);
}

export function computed<T>(fn: () => T): Computed<T> {
  return new Computed<T>(fn);
}

export function effect(fn: () => any): () => void {
  const node = new EffectNode(fn);
  node.runIfNecessary();
  return () => node.dispose();
}

export function batch<T>(fn: () => T): T {
  batchDepth++;
  try {
    return fn();
  } finally {
    batchDepth--;
    if (batchDepth === 0) {
      flushEffects();
    }
  }
}

export function untracked<T>(fn: () => T): T {
  const prev = activeConsumer;
  activeConsumer = null;
  try {
    return fn();
  } finally {
    activeConsumer = prev;
  }
}

export function sharedSignal<T>(key: string, initial: T): Signal<T> {
  const existing = sharedRegistry[key];
  if (existing !== undefined) {
    return existing;
  }
  const created = new Signal<T>(initial);
  sharedRegistry[key] = created;
  return created;
}

export function hasSharedSignal(key: string): boolean {
  return sharedRegistry[key] !== undefined;
}
