// The Digital Goods API and the PaymentRequest that goes with it, as Quest Browser gives them to a store PWA
// (https://developers.meta.com/horizon/documentation/web/ps-iap/), over navigator.horizon.iap. A page written for
// the PWA runs as it is:
//   const service = await window.getDigitalGoodsService('https://quest.meta.com/billing')
//   await service.getDetails([sku]); await service.listPurchases(); await service.consume(purchaseToken)
//   const response = await new PaymentRequest([{ supportedMethods: BILLING, data: { sku } }], details).show()
//   response.details.purchaseToken; await response.complete('success')
// A purchase token is the store's purchase id. The store consumes by SKU, so the tokens seen (listed or bought)
// are remembered with their SKU; an unknown token is looked up in the purchases once before consume gives up.
export const BILLING = 'https://quest.meta.com/billing'

export function install(g, iap) {
  const DOMException = g.DOMException || globalThis.DOMException
  const skuOf = new Map()  // purchaseToken -> sku
  const record = (p) => { if (p && p.purchaseId) skuOf.set(p.purchaseId, p.sku); return p }
  const asPurchase = (p) => ({ itemId: p.sku, purchaseToken: p.purchaseId })
  const listPurchases = () => iap.purchases().then((rows) => rows.map((p) => asPurchase(record(p))))

  const service = Object.freeze({
    // In any order, without the items the store does not know (the API's contract).
    getDetails: (itemIds) => iap.products(Array.from(itemIds || [], String)).then((rows) => rows.map((p) => ({
      itemId: p.sku, title: p.name, description: p.description,
      price: { currency: p.currency, value: (p.amountInHundredths / 100).toFixed(2) },
      type: p.type === 'subscription' ? 'subscription' : 'product',
    }))),
    listPurchases,
    listPurchaseHistory: listPurchases,  // the store keeps no history: the same list, as in Quest Browser
    consume: (purchaseToken) => {
      const token = String(purchaseToken)
      const known = skuOf.has(token) ? Promise.resolve() : listPurchases()
      return known.then(() => {
        const sku = skuOf.get(token)
        if (sku === undefined) throw new DOMException('Unknown purchase token', 'InvalidStateError')
        return iap.consume(sku).then(() => { skuOf.delete(token) })
      })
    },
  })

  g.getDigitalGoodsService = (paymentMethod) => paymentMethod === BILLING
    ? Promise.resolve(service)
    : Promise.reject(new DOMException('unsupported payment method', 'OperationError'))

  // PaymentRequest for the store's billing method only: show() is the store's checkout for data.sku.
  let nextId = 1
  class PaymentRequest extends (g.EventTarget || globalThis.EventTarget) {
    #sku = null; #shown = false
    constructor(methodData, details) {
      super()
      if (!Array.isArray(methodData) || !methodData.length) throw new TypeError('PaymentRequest needs at least one payment method')
      if (!details || !details.total) throw new TypeError('PaymentRequest needs details.total')
      this.id = (details && details.id) || 'payment-' + nextId++
      for (const m of methodData) if (m && m.supportedMethods === BILLING && m.data && m.data.sku != null) { this.#sku = String(m.data.sku); break }
    }
    canMakePayment() { return Promise.resolve(this.#sku !== null) }
    show() {
      if (this.#shown) return Promise.reject(new DOMException('show() was already called', 'InvalidStateError'))
      this.#shown = true
      if (this.#sku === null) return Promise.reject(new DOMException('The payment method is not supported', 'NotSupportedError'))
      const id = this.id
      return iap.purchase(this.#sku).then((p) => {
        record(p)
        const details = { purchaseToken: p.purchaseId }
        return {
          requestId: id, methodName: BILLING, details,
          complete: () => Promise.resolve(), retry: () => Promise.resolve(),
          toJSON: () => ({ requestId: id, methodName: BILLING, details }),
        }
      }, (e) => { throw new DOMException(e && e.message ? e.message : 'The purchase was not completed', 'AbortError') })
    }
    abort() { return Promise.reject(new DOMException('The checkout cannot be aborted', 'InvalidStateError')) }
  }
  g.PaymentRequest = PaymentRequest
  return service
}
