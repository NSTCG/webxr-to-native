import test from 'node:test'; import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { install as installPlatform } from '../src/platform/index.js'
import { BILLING } from '../src/platform/digital-goods.js'
// A fake __native.platform: init settles as told, every other native answers from the table or rejects.
function sandbox({ init = true, answers = {} } = {}) {
  const g = Object.create(null); g.navigator = {}; g.Promise = Promise
  const call = (k) => () => k in answers ? (answers[k] instanceof Error ? Promise.reject(answers[k]) : Promise.resolve(answers[k])) : Promise.reject(new Error(`${k}: no answer`))
  g.__native = fakeNative({ config: { app: { metaAppId: '123' } }, platform: { available: true, init: () => init ? Promise.resolve(true) : Promise.reject(new Error('init failed')), entitled: call('entitled'), user: call('user'), ageCategory: call('ageCategory') } })
  installPlatform(g); return g
}
test('ageCategory maps the native answer through', async () => { const g = sandbox({ answers: { ageCategory: 'teen' } }); assert.equal(await g.navigator.horizon.ageCategory(), 'teen') })
test('ageCategory swallows a rejection into unknown', async () => { const g = sandbox({ answers: { ageCategory: new Error('boom') } }); assert.equal(await g.navigator.horizon.ageCategory(), 'unknown') })
test('ageCategory is unknown when init failed', async () => { const g = sandbox({ init: false, answers: { ageCategory: 'adult' } }); assert.equal(await g.navigator.horizon.ageCategory(), 'unknown'); assert.equal(await g.navigator.horizon.ready, false) })
test('entitled is false on a failed check and on a failed init, never rejected', async () => {
  assert.equal(await sandbox({ answers: { entitled: true } }).navigator.horizon.entitled(), true)
  assert.equal(await sandbox({ answers: { entitled: new Error('not entitled') } }).navigator.horizon.entitled(), false)
  assert.equal(await sandbox({ init: false, answers: { entitled: true } }).navigator.horizon.entitled(), false)
})
test('no horizon without the SDK', () => { const g = Object.create(null); g.navigator = {}; g.__native = fakeNative({ platform: undefined }); installPlatform(g); assert.equal(g.navigator.horizon, undefined) })

// A fake store: two add-ons, what the viewer owns, and a record of the native calls.
function shop({ owned = [], checkout = 'ok', ...opts } = {}) {
  const catalog = [
    { sku: 'hat_red', name: 'Red hat', description: 'A hat', type: 'durable', formattedPrice: '$1.99', currency: 'USD', amountInHundredths: 199 },
    { sku: 'coins_100', name: '100 coins', description: 'Coins', type: 'consumable', formattedPrice: '€0.50', currency: 'EUR', amountInHundredths: 50 },
  ]
  const purchase = (sku, n) => ({ sku, purchaseId: 'p' + n, type: catalog.find(c => c.sku === sku)?.type ?? 'unknown', grantTime: 1, expirationTime: 0, developerPayload: '' })
  const state = { owned: owned.map((sku, i) => purchase(sku, i + 1)), calls: [], n: owned.length }
  const g = Object.create(null); g.navigator = {}; g.Promise = Promise; g.EventTarget = EventTarget; g.DOMException = DOMException
  g.__native = fakeNative({ config: { app: { metaAppId: '123' } }, platform: { available: true, init: () => opts.init === false ? Promise.reject(new Error('init failed')) : Promise.resolve(true),
    iapProducts: (skus) => { state.calls.push(['products', skus]); return Promise.resolve(catalog.filter(c => skus.includes(c.sku))) },
    iapPurchases: () => { state.calls.push(['purchases']); return Promise.resolve(state.owned.map(p => ({ ...p }))) },
    iapCheckout: (sku) => { state.calls.push(['checkout', sku]); if (checkout !== 'ok') return Promise.reject(Object.assign(new Error('user cancelled'), { code: 1 })); const p = purchase(sku, ++state.n); state.owned.push(p); return Promise.resolve({ ...p }) },
    iapConsume: (sku) => { state.calls.push(['consume', sku]); const i = state.owned.findIndex(p => p.sku === sku); if (i < 0) return Promise.reject(new Error('not owned')); state.owned.splice(i, 1); return Promise.resolve(true) },
  } })
  installPlatform(g); return { g, state, iap: g.navigator.horizon.iap }
}
test('horizon.iap lists products and purchases, buys and consumes by SKU', async () => {
  const { iap, state } = shop({ owned: ['hat_red'] })
  assert.deepEqual((await iap.products(['hat_red', 'nope'])).map(p => [p.sku, p.formattedPrice]), [['hat_red', '$1.99']])
  assert.deepEqual((await iap.purchases()).map(p => p.sku), ['hat_red'])
  assert.equal((await iap.purchase('coins_100')).sku, 'coins_100')
  assert.equal(await iap.consume('coins_100'), true)
  assert.deepEqual((await iap.purchases()).map(p => p.sku), ['hat_red'])
  assert.deepEqual(state.calls.map(c => c[0]), ['products', 'purchases', 'checkout', 'consume', 'purchases'])
})
test('horizon.iap rejects when init failed and when the person backs out of the checkout', async () => {
  await assert.rejects(shop({ init: false }).iap.products(['hat_red']), /not initialised/)
  await assert.rejects(shop({ checkout: 'cancel' }).iap.purchase('hat_red'), /user cancelled/)
})
test('Digital Goods: the store billing service answers details and purchases in the API\'s shapes', async () => {
  const { g } = shop({ owned: ['hat_red'] })
  await assert.rejects(g.getDigitalGoodsService('https://play.google.com/billing'), { name: 'OperationError' })
  const service = await g.getDigitalGoodsService(BILLING)
  assert.deepEqual(await service.getDetails(['coins_100', 'hat_red', 'nope']), [
    { itemId: 'hat_red', title: 'Red hat', description: 'A hat', price: { currency: 'USD', value: '1.99' }, type: 'product' },
    { itemId: 'coins_100', title: '100 coins', description: 'Coins', price: { currency: 'EUR', value: '0.50' }, type: 'product' },
  ])
  assert.deepEqual(await service.listPurchases(), [{ itemId: 'hat_red', purchaseToken: 'p1' }])
  assert.deepEqual(await service.listPurchaseHistory(), [{ itemId: 'hat_red', purchaseToken: 'p1' }])
})
test('Digital Goods: a PaymentRequest for the store buys data.sku and answers the purchase token; consume takes the token', async () => {
  const { g, state } = shop()
  const service = await g.getDigitalGoodsService(BILLING)
  const request = new g.PaymentRequest([{ supportedMethods: BILLING, data: { sku: 'coins_100' } }], { total: { label: 'Total', amount: { currency: 'USD', value: '0' } } })
  assert.equal(await request.canMakePayment(), true)
  const response = await request.show()
  assert.equal(response.methodName, BILLING); assert.equal(response.details.purchaseToken, 'p1')
  await response.complete('success')
  await assert.rejects(request.show(), { name: 'InvalidStateError' })
  await service.consume('p1')
  assert.deepEqual(state.calls.map(c => c.join(' ')), ['checkout coins_100', 'consume coins_100'])
  assert.deepEqual(await service.listPurchases(), [])
})
test('Digital Goods: consume looks an unseen token up in the purchases, and rejects one the store does not know', async () => {
  const { g, state } = shop({ owned: ['coins_100'] })
  const service = await g.getDigitalGoodsService(BILLING)
  await service.consume('p1')
  assert.deepEqual(state.calls.map(c => c[0]), ['purchases', 'consume'])
  await assert.rejects(service.consume('p9'), { name: 'InvalidStateError' })
})
test('Digital Goods: a cancelled checkout is an AbortError; another payment method is not supported', async () => {
  const { g } = shop({ checkout: 'cancel' })
  const details = { total: { label: 'Total', amount: { currency: 'USD', value: '0' } } }
  await assert.rejects(new g.PaymentRequest([{ supportedMethods: BILLING, data: { sku: 'hat_red' } }], details).show(), { name: 'AbortError' })
  const other = new g.PaymentRequest([{ supportedMethods: 'basic-card' }], details)
  assert.equal(await other.canMakePayment(), false)
  await assert.rejects(other.show(), { name: 'NotSupportedError' })
})
test('no Digital Goods without the purchase natives or without the SDK', () => {
  const g = Object.create(null); g.navigator = {}; g.__native = fakeNative({ config: { app: { metaAppId: '1' } }, platform: { available: true, init: () => Promise.resolve(true) } }); installPlatform(g)
  assert.equal('getDigitalGoodsService' in g, false); assert.equal(typeof g.navigator.horizon.iap.products, 'function')
})
