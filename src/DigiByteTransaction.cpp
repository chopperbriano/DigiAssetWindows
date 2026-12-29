//
// Created by mctrivia on 17/06/23.
//
// Implementation of DigiByteTransaction (see DigiByteTransaction.h). Covers
// loading and classifying a raw transaction in the constructor, the per-type
// OP_RETURN decoders (exchange rate, KYC, encrypted key, DigiAsset, unknown),
// the asset-transfer replay engine that routes input assets to outputs, and the
// persistence (addToDatabase) and serialization (toJSON) paths used by the
// node's chain analyzer and API.
//

#include "DigiByteTransaction.h"
#include "Log.h"
#include "AppMain.h"
#include "BitIO.h"
#include "DigiAsset.h"
#include "DigiByteDomain.h"
#include "DigiDollar.h"
#include "Log.h"
#include "IPFS.h"
#include "PermanentStoragePool/PermanentStoragePoolList.h"
#include "DigiAssetConstants.h"
#include "SafeMath.h"
#include <chrono>
#include <cmath>
#include <limits>
#include <iostream>

using namespace std;


/**
 * Create a new DigiAsset Object
 */
DigiByteTransaction::DigiByteTransaction() {
    _time = chrono::duration_cast<chrono::milliseconds>(chrono::system_clock::now().time_since_epoch()).count();
}


/**
 * Creates an object that can hold a transactions data including any DigiAssets
 * height is optional but if known will speed things up if provided
 */
DigiByteTransaction::DigiByteTransaction(const string& txid, unsigned int height, bool dontBotherIfNotSpecial) {
    AppMain* main = AppMain::GetInstance();
    DigiByteCore* dgb = main->getDigiByteCore();
    Database* db = main->getDatabase();

    getrawtransaction_t txData = dgb->getRawTransaction(txid);
    if (height == 0) height = dgb->getBlock(txData.blockhash).height;

    //historical context: inputs, sending addresses and watch addresses from the live database,
    //exactly as before the DSIP-0001 refactor
    DecodeContext context;
    context.inputAssets = [db, height](const std::string& inTxid, unsigned int inVout) {
        return db->getAssetUTXO(inTxid, inVout, height);
    };
    context.sendingAddress = [db](const std::string& inTxid, unsigned int inVout) {
        return db->getSendingAddress(inTxid, inVout);
    };
    context.isWatchAddress = [db](const std::string& address) { return db->isWatchAddress(address); };
    decodeFromData(txData, height, dontBotherIfNotSpecial, context);
}

/**
 * Candidate entry point (DSIP-0001): see DigiByteTransaction.h.  The supplied inputs are matched
 * to the transaction's inputs by position and must name the same outpoints.
 */
DigiByteTransaction DigiByteTransaction::decodeCandidate(const getrawtransaction_t& txData, unsigned int height,
                                                         uint64_t time, const std::vector<AssetUTXO>& inputs,
                                                         const std::function<bool(const std::string&)>& isWatchAddress) {
    if (inputs.size() != txData.vin.size()) throw exception("candidate input context does not match the transaction");
    for (size_t i = 0; i < inputs.size(); i++) {
        if ((inputs[i].txid != txData.vin[i].txid) || (inputs[i].vout != txData.vin[i].n)) {
            throw exception("candidate input context is not in transaction order");
        }
    }
    DecodeContext context;
    context.inputAssets = [&inputs](const std::string& inTxid, unsigned int inVout) -> AssetUTXO {
        for (const AssetUTXO& input: inputs) {
            if ((input.txid == inTxid) && (input.vout == inVout)) return input;
        }
        throw exception("candidate input context missing " + inTxid + ":" + std::to_string(inVout));
    };
    context.sendingAddress = [&inputs](const std::string& inTxid, unsigned int inVout) -> std::string {
        for (const AssetUTXO& input: inputs) {
            if ((input.txid == inTxid) && (input.vout == inVout)) return input.address;
        }
        return "";
    };
    context.isWatchAddress = isWatchAddress;
    DigiByteTransaction tx;
    tx.decodeFromData(txData, height, false, context);
    tx._time = time;
    return tx;
}

/**
 * The decoder body shared by the historical constructor and decodeCandidate.  Moved verbatim
 * from the constructor; only the three external lookups now go through context.
 */
void DigiByteTransaction::decodeFromData(const getrawtransaction_t& txData, unsigned int height,
                                         bool dontBotherIfNotSpecial, const DecodeContext& context) {
    //store transaction key data
    _height = height;
    _blockHash = txData.blockhash;
    _time = txData.time;
    _txid = txData.txid;

    //check if we should cheat loading to save time(chain analyzer when not storing non asset utxo data
    if (dontBotherIfNotSpecial) {
        bool mayNeedInputProcessing = false;

        //A DigiDollar transaction always needs full processing: its value outputs carry 0 DGB and
        //no DigiAssets, so every later shortcut would throw them away.  Checked before the
        //OP_RETURN scan because a redemption with no change carries no OP_RETURN at all.
        if (DigiDollar::typeFromVersion(txData.version) != DigiDollar::TX_NONE) {
            mayNeedInputProcessing = true;
        }

        //check if there is an op_return
        for (const vout_t& vout: txData.vout) {
            if (vout.scriptPubKey.type != "nulldata") continue;
            mayNeedInputProcessing = true;
            break;
        }

        //large transactions can only be DigiAsset transactions or normal so check if DigiAsset Transaction if large.
        //DigiDollar is the exception: it is neither, and a transfer consolidating many DigiDollar
        //inputs trips the >5 test, so exclude it or its balances silently go unrecorded.
        if ((mayNeedInputProcessing) && (txData.vin.size() > 5) &&
            (DigiDollar::typeFromVersion(txData.version) == DigiDollar::TX_NONE)) {
            unsigned char opcode;
            BitIO dataStream;
            DigiAsset::decodeAssetTxHeader(txData, _assetTransactionVersion, opcode, dataStream);
            if (opcode == 0) mayNeedInputProcessing = false; //not a DigiAsset transaction
        }

        //if it doesn't need input processing then
        if (!mayNeedInputProcessing) {
            // we only need to copy the txid and vout for each input so they can be cleared
            // no need to check if there is any assets on inputs or add the outputs
            for (const vin_t& vin: txData.vin) {
                //if a coinbase transaction don't look up the input
                if (vin.txid.empty()) break;

                //find any assets on input utxos
                AssetUTXO input;
                input.txid = vin.txid;
                input.vout = static_cast<uint16_t>(vin.n);
                _inputs.push_back(input);
            }
            _txType = STANDARD;
            return;
        }
    }

    //copy input data
    _assetFound = false;
    for (const vin_t& vin: txData.vin) {
        //if a coinbase transaction don't look up the input
        if (vin.txid.empty()) {
            break;
        }

        //find any assets on input utxos
        AssetUTXO input = context.inputAssets(vin.txid, vin.n);
        if (!input.assets.empty()) _assetFound = true;
        _inputs.push_back(input);
    }

    //copy output data
    for (const vout_t& vout: txData.vout) {
        AssetUTXO output;
        output.txid = txData.txid;
        output.vout = static_cast<uint16_t>(vout.n);
        output.address = (vout.scriptPubKey.addresses.empty()) ? "" : vout.scriptPubKey.addresses[0];
        output.digibyte = vout.valueS;
        _outputs.emplace_back(output);
    }

    //DigiDollar is checked before the OP_RETURN based types because it is identified by the
    //transaction version rather than by output layout, and because a redemption that produces no
    //DigiDollar change carries no OP_RETURN at all and would otherwise be missed entirely.
    if (decodeDigiDollar(txData)) return;

    //find index of op_return
    int dataIndex = -1;
    for (size_t i = 0; i < txData.vout.size(); i++) {
        if (txData.vout[i].scriptPubKey.type != "nulldata") continue;
        //Skip a DigiDollar metadata OP_RETURN.  A transaction can legitimately carry both a
        //DigiAsset OP_RETURN and a DigiDollar one; matching the DigiAsset decoders against the
        //wrong output would make the asset transfer invisible.  Only applied from the DigiDollar
        //activation height so historical decoding is unchanged.
        if ((height >= DigiAssetConstants::DIGIDOLLAR_ACTIVATION_HEIGHT) &&
            (txData.vout[i].scriptPubKey.hex.rfind("6a024444", 0) == 0)) {
            continue;
        }
        dataIndex = i;
        break;
    }
    if (dataIndex == -1) return;

    //Check different tx types
    if (decodeKYC(txData, dataIndex, context)) return;
    if (decodeExchangeRate(txData, dataIndex, context)) return;
    if (decodeEncryptedKeyTx(txData, dataIndex)) return;
    if (decodeAssetTX(txData, dataIndex)) return;
    storeUnknown(txData, dataIndex);

    ///if any new special case types are added make sure they have no more than 5 inputs allowed or
    ///modify the mayNeedInputProcessing algorithm above to check for them.
}

/**
 * Looks to see if there is exchange rate data encoded in the transaction and we are tracking it
 * New exchange rate addresses are automatically added to tracking if they are defined in a DigiAsset
 * @param txData
 * @return if there was exchange rate data
 */
bool DigiByteTransaction::decodeExchangeRate(const getrawtransaction_t& txData, int dataIndex, const DecodeContext& context) {
    //quick check op_return in correct spot
    if (dataIndex != 0) return false;

    //exchange rate transactions always have 1 input and 2 outputs
    if (txData.vin.size() != 1) return false;
    if (txData.vout.size() != 2) return false;

    //check first output is an op_return.  A header BitIO cannot read (it throws out_of_range on a
    //reserved opcode or a push longer than the data) is simply not an exchange rate - letting it
    //escape stalled the indexer on this block for good.
    BitIO dataStream;
    try {
        dataStream = BitIO::makeHexString(txData.vout[0].scriptPubKey.hex);
        if (!dataStream.checkIsBitcoinOpReturn()) return false;                         //not an OP_RETURN
        if (dataStream.getBitcoinDataHeader() != BITIO_BITCOIN_TYPE_DATA) return false; //not data
        dataStream = dataStream.copyBitcoinData();                                      //strip the header out
    } catch (const out_of_range&) {
        return false;
    }

    //check data is a multiple of 8 bytes
    if (dataStream.getLength() % 64 != 0) return false;

    //check only 1 address in output 2, and it is an exchange address
    if (txData.vout[1].scriptPubKey.addresses.size() != 1) return false;
    string address = txData.vout[1].scriptPubKey.addresses[0];
    if (!context.isWatchAddress(address)) return false;

    //check input utxo is from same address as output 2
    if (address != context.sendingAddress(txData.vin[0].txid, txData.vin[0].n)) return false;

    //if we get to this line the transaction is an exchange rate transaction

    //record exchange rates
    while (dataStream.getPosition() != dataStream.getLength()) {
        _exchangeRate.emplace_back(dataStream.getDouble());
    }
    _txType = EXCHANGE_PUBLISH;

    return true;
}

/**
 * Looks to see if there is KYC data encoded in the transaction and decodes it if there is
 * @param txData
 * @return true if there is KYC data in the transaction
 */
bool DigiByteTransaction::decodeKYC(const getrawtransaction_t& txData, int dataIndex, const DecodeContext& context) {
    //quick check op_return in correct spot
    if (dataIndex != 1) return false;

    //process.  out_of_range here means the OP_RETURN was too short to hold what the layout needs
    //(BitIO ran off the end); that makes it not a KYC transaction rather than a reason to stall the
    //indexer on this block, which is what happened when it escaped.  The address lookups (through the
    //DSIP-0001 decode context) throw Database exceptions, not out_of_range, so a database fault still fails the block and retries.
    unsigned int txType;
    try {
        txType = _kycData.processTX(txData, _height, [&context](string txid, unsigned int vout) -> string {
            return context.sendingAddress(txid, vout);
        });
    } catch (const out_of_range&) {
        _kycData = KYC();
        return false;
    }
    if (txType == KYC::NA) return false;
    if (txType == KYC::VERIFY) {
        _txType = KYC_ISSUANCE;
    } else { //KYC::REVOKE
        _txType = KYC_REVOKE;
    }
    return true;
}

/**
 * Checks to see if a transaction is an Encrypted Key Tx
 * @param txData
 * @param dataIndex
 * @return
 */
bool DigiByteTransaction::decodeEncryptedKeyTx(const getrawtransaction_t& txData, int dataIndex) {
    //quick check op_return in correct spot
    if (dataIndex != 1) return false;

    //check if valid
    if (txData.vin.size() != 1) return false;
    if ((txData.vout.size() < 2) || (txData.vout.size() > 3)) return false;
    if (txData.vout[0].valueS != 650) return false;

    //store
    _txType = ENCRYPTED_KEY;
    _opReturnHex = txData.vout[dataIndex].scriptPubKey.hex;
    return true;
}

/**
 * Stores an unknown op_return data if doesn't match known structure
 * @param txData
 * @param dataIndex
 */
/**
 * Decodes a DigiDollar mint, transfer or redemption.
 *
 * DigiAsset Core does not validate DigiDollar - the node already did that before the block was
 * accepted - so this only reads what the transaction declares about itself.  The version marker
 * is checked first because it is a single integer compare and rules out every ordinary
 * transaction before any script is touched.
 *
 * @param txData chain data
 * @return true if this is a DigiDollar transaction
 */
bool DigiByteTransaction::decodeDigiDollar(const getrawtransaction_t& txData) {
    DigiDollar::Metadata metadata;
    if (!DigiDollar::decodeMetadata(txData, _height, metadata)) return false;

    switch (metadata.type) {
        case DigiDollar::TX_MINT: {
            _txType = DIGIDOLLAR_MINT;
            _ddMinted = metadata.amounts.empty() ? 0 : metadata.amounts[0];
            _ddLockHeight = static_cast<unsigned int>(metadata.lockHeight);
            _ddLockTier = metadata.lockTier;
            _ddVaultOutput = DigiDollar::findVaultOutput(txData);
            if (_ddVaultOutput >= 0) {
                _ddCollateral = txData.vout[_ddVaultOutput].valueS;
            }
            break;
        }
        case DigiDollar::TX_TRANSFER:
            _txType = DIGIDOLLAR_TRANSFER;
            break;
        case DigiDollar::TX_REDEEM:
            _txType = DIGIDOLLAR_REDEEM;
            break;
        default:
            return false;
    }

    //Map the declared amounts onto outputs.  This deliberately returns nothing when the counts
    //disagree, in which case we record the transaction type but no balances rather than writing a
    //guess the chain could never correct.
    _ddOutputs = DigiDollar::mapAmountsToOutputs(txData, metadata);
    if (_ddOutputs.empty() && !metadata.amounts.empty() && (metadata.type != DigiDollar::TX_REDEEM)) {
        Log::GetInstance()->addMessage(
                "DigiDollar amounts in " + _txid + " do not line up with its outputs, balances not recorded",
                Log::WARNING);
    }
    return true;
}

void DigiByteTransaction::storeUnknown(const getrawtransaction_t& txData, int dataIndex) {
    if (dataIndex == -1) return;

    _txType = STANDARD;
    _opReturnHex = txData.vout[dataIndex].scriptPubKey.hex;
}

/**
 * Looks to see if there is DigiAsset Transaction in the transaction and decodes it if there is
 * @param txData
 */
bool DigiByteTransaction::decodeAssetTX(const getrawtransaction_t& txData, int dataIndex) {
    //get the DigiAsset header and read the version and opcode
    unsigned char opcode;
    BitIO dataStream;
    DigiAsset::decodeAssetTxHeader(txData, _assetTransactionVersion, opcode, dataStream);

    if (opcode == 0) {
        return false; //invalid op code
    }
    if (opcode < 16) {

        //try to build the DigiAsset Object that is encoded in chain
        try {

            //check if any assets where burnt since assets are not transferred during an issuance
            if (_assetFound) _unintentionalBurn = true;

            //create the asset
            _newAsset = DigiAsset{txData, _height, _assetTransactionVersion, opcode, dataStream};
            AssetUTXO input;
            input.digibyte = 0;
            input.assets = vector<DigiAsset>{_newAsset};
            decodeAssetTransfer(dataStream, vector<AssetUTXO>{input}, DIGIASSET_ISSUANCE);
            _txType = DIGIASSET_ISSUANCE;
            return true;
        } catch (const DigiAsset::exception& e) {
            return false;
        } catch (const out_of_range& e) {
            //The transfer section ran off the end of the data (a valid issuance header followed by
            //a truncated instruction).  This used to escape and stall the indexer on this block for
            //good, so no node has ever recorded such an issuance: treating it as not an issuance
            //changes no existing balance.
            Log::GetInstance()->addMessage("Transaction " + _txid + " in block " + std::to_string(_height) +
                                                   ": issuance data could not be read (" + e.what() +
                                                   ") - not treated as an issuance",
                                           Log::WARNING);
            for (AssetUTXO& output: _outputs) output.assets.clear();
            return false;
        }
    } else if (opcode < 48) {

        //check if valid transfer or burn
        bool burn = (opcode >= 0x20);
        if ((opcode % 16) != 5) {
            return false; //invalid transfer opcode
        }

        if (!_assetFound) {
            return false;
        }

        //do transfer
        try {
            decodeAssetTransfer(dataStream, _inputs, burn ? DIGIASSET_BURN : DIGIASSET_TRANSFER);
        } catch (const DigiAsset::exceptionRuleFailed& e) {
            //Every asset output is cleared, the change output included.  That is deliberate: if
            //change survived a violation a sender could declare everything as change and sidestep
            //the royalty entirely.  There is also no alternative - the transaction is already on
            //chain and its inputs are spent, so assets that may not move to the outputs have
            //nowhere left to exist.  See docs/asset-rules-and-burns.md.
            //
            //It used to happen with nothing written anywhere, which is why it went unnoticed.
            Log* log = Log::GetInstance();
            log->addMessage("Transaction " + _txid + " in block " + std::to_string(_height) +
                                    " broke an asset rule(" + e.what() +
                                    ").  Every asset output it carries is being destroyed, including any change.",
                            Log::WARNING);
            _unintentionalBurn = true;
            _diagnostics.ruleFailure = true;
            for (AssetUTXO& output: _outputs) {
                output.assets.clear();
            }
            return false;
        } catch (const DigiAsset::exception& e) {
            _diagnostics.assetDecodeException = true;
            _diagnostics.assetDecodeReason = e.what();
            return false;
        } catch (const out_of_range& e) {
            _diagnostics.ruleCheckSkipped = true;
            //Kept exactly as upstream has it, outputs NOT cleared: the transfer is recorded as if
            //its rules passed.  The usual cause is a royalty asset whose exchange rate is unknown at
            //this height ("Unknown Exchange Rate"), so the royalty goes unchecked.  Clearing the
            //outputs here would be stricter, but would also make this fork disagree with every
            //upstream node about who holds those assets - so it is logged instead, for a fix agreed
            //upstream.
            Log::GetInstance()->addMessage("Transaction " + _txid + " in block " + std::to_string(_height) +
                                                   ": asset rules could not be checked (" + e.what() +
                                                   ") - recorded as upstream does, with its outputs as sent",
                                           Log::WARNING);
            return false;
        }
        _txType = burn ? DIGIASSET_BURN : DIGIASSET_TRANSFER;
        return true;
    }
    return false;
}

/**
 * Helper function to handle processing where assets are now after this transaction
 * @param dataStream - with pointer at transfer section
 * @param inputAssets - list of input assets to this transaction
 * @param type - type of transaction(see constants)
 *    1 - Issuance
 *    2 - Transfer
 *    3 - Burn
 */
void DigiByteTransaction::decodeAssetTransfer(BitIO& dataStream, const vector<AssetUTXO>& inputAssets, uint8_t type) {
    bool allowSkip = true;
    size_t index = 0;

    //get list of input assets
    vector<vector<DigiAsset>> inputs;
    for (const AssetUTXO& vin: inputAssets) {
        if (vin.assets.empty()) continue;
        inputs.emplace_back(vin.assets); //copy the assets
    }

    //An invalid instruction undoes every instruction before it: nothing reaches the outputs and
    //all the input assets fall through to change below, where the asset rules are checked.
    auto abandonInstructions = [&]() {
        _diagnostics.transferFallback = true; //DSIP-0001 diagnostic only (overflow, safety-rule truncation or any invalid instruction); allocation below is unchanged
        //remove any assets that where already applied
        for (AssetUTXO& vout: _outputs) {
            vout.assets.clear();
        }

        //reset inputs
        inputs.clear();
        for (const AssetUTXO& vin: inputAssets) {
            if (vin.assets.empty()) continue;
            inputs.emplace_back(vin.assets); //copy the assets
        }
    };
    const bool safetyRules = (_height >= DigiAssetConstants::ASSET_SAFETY_RULES_HEIGHT);

    //read transfer instructions
    size_t footerBitCount = (type == DIGIASSET_ISSUANCE) ? 8 : 0;
    while (dataStream.getNumberOfBitLeft() > footerBitCount) {
        //read the instruction
        bool skip, range, percent;
        uint16_t output;
        uint32_t percentByte;
        uint64_t fixedAmount;
        try {
            skip = dataStream.getBits(1);
            range = dataStream.getBits(1);
            percent = dataStream.getBits(1);
            output = range ? dataStream.getBits(13) : dataStream.getBits(5);
            // Read the amount bits now (to keep the bitstream aligned) but DEFER the
            // percent-mode inputs[index][0] dereference until after the index bounds
            // check inside the try below - a bare operator[] OOB is UB and is NOT
            // caught by the catch at the bottom of this loop. (audit MUST-FIX #1)
            percentByte = percent ? (dataStream.getBits(8) + 1) : 0; //0xff=100%, 0x00=0.39%
            fixedAmount = percent ? 0 : dataStream.getFixedPrecision();
        } catch (const out_of_range&) {
            //Before the safety rules this escaped to decodeAssetTX, which returned with the
            //earlier instructions' assets still on the outputs and no asset rule checked: one
            //valid instruction followed by a stray byte moved a royalty/KYC/signer asset freely.
            if (!safetyRules) throw;
            abandonInstructions();
            break;
        }
        uint64_t amount = 0;
        uint64_t totalAmount = 0;

        //there was an error in legacy code that a 0 amount causes the input to get wasted and go to change
        if ((_assetTransactionVersion < 3) && (type != DIGIASSET_ISSUANCE) && (_inputs[0].assets.empty())) {
            break;
        }

        //remove assets from input
        try {

            //check that input has assets
            if ((index >= inputs.size()) || (inputs[index].empty())) {
                throw DigiAsset::exceptionInvalidTransfer();
            } //Request from input with no assets

            //now that index is bounds-checked, it's safe to compute the amount
            //(percent mode reads inputs[index][0]).
            //
            //No 64-bit wrap-around (22 Dec 2026): (output + 1) * amount used to wrap, so a range transfer of
            //17,979,282,722,913,793 units to 1,026 outputs took (1026 x amount) mod 2^64 = 2 units from its inputs
            //and credited every output with the full amount: units of locked assets minted from nothing. A total
            //that does not fit in 64 bits is an invalid transfer, handled like any other (the catch below: nothing
            //is credited and the inputs go to change). Results that never overflowed are unchanged.
            //The percent share keeps its original formula, wrap included: a wrapped share is always smaller than
            //the input it comes from, so it can never credit more than it takes, and changing it would rewrite
            //how every node already recorded those transfers.
            amount = percent ? (inputs[index][0].getCount() * percentByte / 256) : fixedAmount;
            if (!SafeMath::transferTotal(range, output, amount, totalAmount)) {
                throw DigiAsset::exceptionInvalidTransfer("Transfer amount overflows");
            }

            //get
            uint64_t leftToRemoveFromInputs = totalAmount;
            DigiAsset removedAsset = inputs[index][0];
            while (leftToRemoveFromInputs > 0) {
                //check that input has assets
                if ((index >= inputs.size()) || (inputs[index].empty())) {
                    throw DigiAsset::exceptionInvalidTransfer();
                } //Request from input with no assets

                //get number available
                uint64_t currentAmount = inputs[index][0].getCount();

                //check asset id matched
                if (inputs[index][0] != removedAsset) {
                    throw DigiAsset::exceptionInvalidTransfer();
                } //Different asset then expected;

                //see if we used them all up
                allowSkip = true; //make sure true for all instructions except where ends on exactly 0 leftToRemoveFromInputs
                if ((currentAmount < leftToRemoveFromInputs) && (inputs[index][0].isHybrid())) {
                    throw DigiAsset::exceptionInvalidTransfer();
                } //"Hybrid assets can't rap over inputs;
                if (currentAmount <= leftToRemoveFromInputs) {
                    //used all assets in the input up
                    leftToRemoveFromInputs -= currentAmount;
                    inputs[index].erase(inputs[index].begin());
                    if (inputs[index].empty()) {
                        //used all inputs up so move to next
                        index++;
                        allowSkip = false; //exactly 0 leftToRemoveFromInputs so disable skip
                    }
                } else {
                    //there are assets leftToRemoveFromInputs in the input
                    inputs[index][0].removeCount(leftToRemoveFromInputs);
                    leftToRemoveFromInputs = 0;
                }
            }

            //apply removed assets to outputs
            if (totalAmount > 0) {
                if ((type == DIGIASSET_BURN) && (!range) && (output == 31)) {
                    //burn asset so do nothing
                } else {
                    size_t startI = range ? 0 : output;
                    removedAsset.setCount(amount);
                    if (output >= _outputs.size()) {
                        throw DigiAsset::exceptionInvalidTransfer();
                    } //Tried to send to an output that doesn't exist
                    for (size_t vout = startI; vout <= output; vout++) {
                        addAssetToOutput(vout, removedAsset);
                    }
                }
            }

            //skip remainder of vin inputs if called for
            if (skip) {
                if (allowSkip) index++; //ignore skip if last instruction emptied the input
                allowSkip = true;
            }
        } catch (const std::exception& e) {
            abandonInstructions();
            break; //breaks the while (dataStream.getNumberOfBitLeft() > footerBitCount) loop
        }
    }

    //see if any change
    size_t lastOutput = _outputs.size() - 1;
    for (const vector<DigiAsset>& input: inputs) {
        for (const DigiAsset& asset: input) {
            //check there is something there(sometimes count 0)
            if (asset.getCount() == 0) {
                continue;
            }

            //something left over so see if already in list
            _diagnostics.implicitLeftover = true; //DSIP-0001 diagnostic only
            bool needAdding = true;
            if (asset.isAggregable()) { //only search on aggregable
                for (DigiAsset& assetTest: _outputs[lastOutput].assets) {
                    if (assetTest.getAssetIndex() == asset.getAssetIndex()) {
                        //already there so add the amount.  Kept exactly as DigiAsset Core does it (a sum past
                        //2^64 wraps): every node must agree, and the whole chain's issuances add up to 0.24% of
                        //2^64 (scan of 24 Dec 2026), so no output has ever got near it.  A wrap can only lose
                        //units, never create them.
                        assetTest.addCount(asset.getCount());
                        needAdding = false;
                        break;
                    }
                }
            }

            //not found so add
            if (needAdding) addAssetToOutput(lastOutput, asset);
        }
    }

    //check rules where followed if there were any
    if (type != DIGIASSET_ISSUANCE) {
        checkRulesPass();
    }

    //make sure no outputs with assets are op_return data
    for (AssetUTXO& output: _outputs) {
        if ((output.address == "") && (!output.assets.empty())) {
            output.assets.clear();
            _unintentionalBurn = true;
        }
    }
}

/**
 * Checks rules pass.
 * Throws exception DigiAsset::exceptionRuleFailed if they don't
 */
void DigiByteTransaction::checkRulesPass() const {
    for (const AssetUTXO& utxo: _inputs) {
        for (const DigiAsset& asset: utxo.assets) asset.checkRulesPass(_inputs, _outputs, _height, _time);
    }
}


unsigned int DigiByteTransaction::getInputCount() const {
    return _inputs.size();
}

AssetUTXO DigiByteTransaction::getInput(size_t n) const {
    return _inputs[n];
}

unsigned int DigiByteTransaction::getOutputCount() const {
    return _outputs.size();
}

AssetUTXO DigiByteTransaction::getOutput(size_t n) const {
    return _outputs[n];
}


bool DigiByteTransaction::isStandardTransaction() const {
    return (_txType == STANDARD);
}

bool DigiByteTransaction::isNonAssetTransaction() const {
    if (isUnintentionalBurn()) return false;
    return ((_txType < DIGIASSET_ISSUANCE) || (_txType > DIGIASSET_BURN));
}

bool DigiByteTransaction::isIssuance() const {
    return (_txType == DIGIASSET_ISSUANCE);
}

bool DigiByteTransaction::isTransfer(bool includeIntentionalBurn) const {
    if (_txType == DIGIASSET_TRANSFER) return true;
    if (includeIntentionalBurn && (_txType == DIGIASSET_BURN)) return true;
    return false;
}

bool DigiByteTransaction::isBurn(bool includeUnintentionalBurn) const {
    if (_txType == DIGIASSET_BURN) return true;
    if (!includeUnintentionalBurn) return false;
    return isUnintentionalBurn();
}

bool DigiByteTransaction::isUnintentionalBurn() const {
    if (_unintentionalBurn) return true;
    if (_txType != STANDARD) return false;
    return _assetFound;
}

bool DigiByteTransaction::isKYCTransaction() const {
    return ((_txType == KYC_REVOKE) || (_txType == KYC_ISSUANCE));
}

bool DigiByteTransaction::isKYCRevoke() const {
    return (_txType == KYC_REVOKE);
}

bool DigiByteTransaction::isKYCIssuance() const {
    return (_txType == KYC_ISSUANCE);
}

KYC DigiByteTransaction::getKYC() const {
    return _kycData;
}

bool DigiByteTransaction::isDigiDollarTransaction() const {
    return (_txType == DIGIDOLLAR_MINT) || (_txType == DIGIDOLLAR_TRANSFER) || (_txType == DIGIDOLLAR_REDEEM);
}

bool DigiByteTransaction::isDigiDollarMint() const {
    return (_txType == DIGIDOLLAR_MINT);
}

bool DigiByteTransaction::isDigiDollarRedeem() const {
    return (_txType == DIGIDOLLAR_REDEEM);
}

bool DigiByteTransaction::isExchangeTransaction() const {
    return (_txType == EXCHANGE_PUBLISH);
}

size_t DigiByteTransaction::getExchangeRateCount() const {
    return _exchangeRate.size();
}

double DigiByteTransaction::getExchangeRate(uint8_t i) const {
    if (i >= _exchangeRate.size()) throw out_of_range("Non existent exchange rate");
    return _exchangeRate[i];
}

ExchangeRate DigiByteTransaction::getExchangeRateName(uint8_t i) const {
    if (i >= _exchangeRate.size()) throw out_of_range("Non existent exchange rate");
    string name;
    for (size_t offset = 0; offset < DigiAssetConstants::standardExchangeRatesCount; offset += 10) {
        if (_outputs[1].address == DigiAssetConstants::standardExchangeRates[offset].address) {
            name = DigiAssetConstants::standardExchangeRates[offset + i].name;
        }
    }
    ExchangeRate result;
    result.address = _outputs[1].address;
    result.index = i;
    result.name = name;
    return result;
}

/**
 * Handles adding an asset to a specific output
 * @param output - index of output to add the asset to
 * @param asset - asset to be added
 */
void DigiByteTransaction::addAssetToOutput(size_t output, const DigiAsset& asset) {
    //see if asset already in output
    if (asset.isAggregable() && (!_outputs[output].assets.empty())) {
        for (DigiAsset& existingOutput: _outputs[output].assets) {
            if (existingOutput.getAssetIndex(true) == asset.getAssetIndex(true)) {
                //as DigiAsset Core: see the change loop in decodeAssetTransfer for why a sum is not checked
                existingOutput.addCount(asset.getCount());
                return;
            }
        }
    }

    //add asset to end of assets on the output
    _outputs[output].assets.emplace_back(asset);
}

/**
 * Adds the transaction to the database
 */
void DigiByteTransaction::addToDatabase() {
    AppMain* main = AppMain::GetInstance();
    Database* db = main->getDatabase();

    //set to process all changes at once
    db->startTransaction();

    //add special tx types
    switch (_txType) {
        case KYC_ISSUANCE: {
            db->addKYC(_kycData.getAddress(), _kycData.getCountry(), _kycData.getName(), _kycData.getHash(), _height);

            break;
        }
        case KYC_REVOKE: {
            db->revokeKYC(_kycData.getAddress(), _height);
            break;
        }
        case EXCHANGE_PUBLISH: {
            for (size_t index = 0; index < _exchangeRate.size(); index++) {
                if (isnan(_exchangeRate[index])) continue;
                db->addExchangeRate(_outputs[1].address, index, _height, _exchangeRate[index]);
            }
            break;
        }
        case DIGIASSET_ISSUANCE: {
            //Set that caches based on new issuances should be deleted
            main->getRpcCache()->newAssetIssued();

            //add to the database and get the asset index number
            bool indexAlreadySet = _newAsset.isAssetIndexSet();
            uint64_t assetIndex = db->addAsset(_newAsset);

            //see if part of a PSP and pin files for those we subscribe to
            PermanentStoragePoolList* pools = main->getPermanentStoragePoolList();
            pools->processNewMetaData(*this, assetIndex, _newAsset.getCID());

            //Handle DigiByte Domain Assets
            DigiByteDomain::processAssetIssuance(_newAsset);

            //set that assetIndex on the outputs if not set
            if (indexAlreadySet) break;
            for (AssetUTXO& vout: _outputs) {
                if (vout.assets.empty()) continue;
                for (DigiAsset& asset: vout.assets) {
                    asset.setAssetIndex(assetIndex);
                }
            }
            if (isIssuance()) _newAsset.setAssetIndex(assetIndex);
            break;
        }
        case ENCRYPTED_KEY: {
            //add op_return data to database
            db->addEncryptedKey(_outputs[0].address, Blob(_opReturnHex));
            break;
        }
        case DIGIDOLLAR_MINT: {
            //record the collateral vault before its DigiDollar so a partial write can never leave
            //DigiDollar in circulation with nothing backing it in our books
            if ((_ddVaultOutput >= 0) && (_ddCollateral > 0)) {
                const AssetUTXO& vault = _outputs[_ddVaultOutput];
                db->createDigiDollarVault(_txid, static_cast<uint16_t>(_ddVaultOutput), vault.address,
                                          _ddCollateral, _ddMinted, _ddLockHeight, _ddLockTier, _height);
            }
            break;
        }
        case DIGIDOLLAR_TRANSFER:
        case DIGIDOLLAR_REDEEM: {
            //nothing beyond the per output handling below
            break;
        }
        case STANDARD: {
            if (!_opReturnHex.empty()) {
                db->addUnknown(_txid, Blob(_opReturnHex));
            }
            break;
        }
    }

    //Spending a DigiDollar output destroys that balance, and spending a vault output is what a
    //redemption looks like.  These run for every input rather than only on transactions we typed
    //as DigiDollar, so that a DigiDollar output spent by some other transaction shape still
    //clears.  They are gated on the activation height because nothing below it can be DigiDollar,
    //and two extra indexed lookups per input across the pre-activation chain would cost far more
    //sync time than the entire rest of this feature.
    bool checkDigiDollarSpends = (_height >= DigiAssetConstants::DIGIDOLLAR_ACTIVATION_HEIGHT);

    //mark spent old UTXOs
    for (const AssetUTXO& vin: _inputs) {
        if (vin.txid == "") continue; //coinbase
        db->spendUTXO(vin.txid, vin.vout, _height, _txid);

        if (!checkDigiDollarSpends) continue;
        db->spendDigiDollarUTXO(vin.txid, vin.vout, _height, _txid);
        db->redeemDigiDollarVault(vin.txid, vin.vout, _height, _txid);
    }

    //add new DigiDollar outputs
    for (const auto& ddOutput: _ddOutputs) {
        const AssetUTXO& vout = _outputs[ddOutput.first];
        db->createDigiDollarUTXO(_txid, ddOutput.first, vout.address, ddOutput.second, _height);
    }

    //add utxos
    bool isIssuance = (_txType == DIGIASSET_ISSUANCE);
    for (const AssetUTXO& vout: _outputs) {
        db->createUTXO(vout, _height, isIssuance);
    }

    //handle votes
    for (const AssetUTXO& vout: _outputs) {
        if (vout.assets.empty()) continue;
        for (const DigiAsset& asset: vout.assets) {
            if (!asset.getRules().getIfValidVoteAddress(vout.address)) continue;
            db->addVote(vout.address, asset.getAssetIndex(), asset.getCount(), _height);
        }
    }

    //finalise changes
    db->endTransaction();
}

/**
 * If there is an asset issuance will lookup its assetIndex
 * other then chain explorer that sets this through the addToDatabase function this should always be run before using getAssetIndex on any asset in
 */
void DigiByteTransaction::lookupAssetIndexes() {
    //see if we even need to do the setting
    if (!isIssuance()) return;
    if (_newAsset.isAssetIndexSet()) return;

    //find first vout with asset
    unsigned int index;
    for (const AssetUTXO& vout: _outputs) {
        if (vout.assets.empty()) continue;
        index = vout.vout;
        break;
    }

    //lookup assetIndex from database
    _newAsset.lookupAssetIndex(_txid, index);
    uint64_t assetIndex = _newAsset.getAssetIndex();

    //set all vouts
    for (AssetUTXO& vout: _outputs) {
        if (vout.assets.empty()) continue;
        for (DigiAsset& asset: vout.assets) {
            asset.setAssetIndex(assetIndex);
        }
    }
}

/**
 * Converts DigiByteTransaction Object into JSON for outputting by API.
 *
 * @param original - A Json::Value object that may contain existing data to which this method will add.
 *
 * @return Value - Returns a Json::Value object that represents the DigiByteTransaction in JSON format.
 *                 The JSON object contains the following keys and their expected data types:
 *
 * - txid (string): The transaction ID.
 * - blockhash (string): The hash of the block containing the transaction.
 * - height (int): The height of the block containing the transaction.
 * - time (int): The timestamp of the transaction.
 * - vin (Json::Array): Array of inputs, each with the following fields:
 *   - txid (string): The transaction ID of the input.
 *   - vout (int): The output index of the input.
 *   - address (string): The address associated with the input.
 *   - valueS (unsigned int): The DigiByte value of the input in satoshis.
 *   - assets (array): An array of assets involved in the input, represented in simplified JSON format.
 *                     See DigiAsset::toJSON documentation for the format
 * - vout (Json::Array): Array of outputs, each with the following fields:
 *   - n (int): The output index.
 *   - address (string): The address associated with the output.
 *   - valueS (unsigned int): The DigiByte value of the output in satoshis.
 *   - assets (array): An array of assets involved in the output, represented in simplified JSON format.
 *                     See DigiAsset::toJSON documentation for the format
 * - issued (Json::Object, if applicable): See DigiAsset::toJSON documentation for the format.
 * - exchange (Json::Array, if applicable): Array of exchange rates, each with the following fields:
 *   - address (string): The address associated with the exchange rate.
 *   - index (unsigned int): The index of the exchange rate.
 *   - name (string if applicable): The name of the exchange rate.
 *   - rate (double): The actual exchange rate.
 * - kyc (Json::Object, if applicable): KYC information with the following fields:
 *   - address (string): The address associated with the KYC.
 *   - country (string): The country associated with the KYC(ISO 3166-1 alpha-3).
 *   - name (string, optional): The name associated with the KYC(name or hash not both).
 *   - hash (string, optional): The hash associated with the KYC(name or hash not both).
 *   - revoked (bool): Indicates whether the KYC is beign revoked
 */
Value DigiByteTransaction::toJSON(const Value& original) const {
    Json::Value result = original;
    bool addingToOriginal = !original.empty();

    // Get basic data
    result["txid"] = _txid;
    result["blockhash"] = _blockHash;
    result["height"] = _height;
    result["time"] = static_cast<Json::UInt64>(_time);

    // Add vin data
    Json::Value inputsArray(Json::arrayValue);
    for (size_t i = 0; i < _inputs.size(); i++) {
        const AssetUTXO& input = _inputs[i];
        Json::Value inputObject = addingToOriginal ? result["vin"][static_cast<Json::ArrayIndex>(i)]
                                                   : Json::objectValue; //load original or blank
        inputObject["txid"] = input.txid;
        inputObject["vout"] = input.vout;
        inputObject["address"] = input.address;
        inputObject["valueS"] = static_cast<Json::UInt64>(input.digibyte);

        Json::Value assetArray(Json::arrayValue);
        for (const DigiAsset& asset: input.assets) {
            assetArray.append(asset.toJSON(true));
        }
        inputObject["assets"] = assetArray;
        inputsArray.append(inputObject);
    }
    result["vin"] = inputsArray;

    // Add vout data
    Json::Value outputArray(Json::arrayValue);
    for (size_t i = 0; i < _outputs.size(); i++) {
        const AssetUTXO& output = _outputs[i];
        Json::Value outputObject = addingToOriginal ? result["vout"][static_cast<Json::ArrayIndex>(i)]
                                                    : Json::objectValue; //load original or blank
        outputObject["n"] = output.vout;
        outputObject["address"] = output.address;
        outputObject["valueS"] = static_cast<Json::UInt64>(output.digibyte);

        Json::Value assetArray(Json::arrayValue);
        for (const DigiAsset& asset: output.assets) {
            assetArray.append(asset.toJSON(true));
        }
        outputObject["assets"] = assetArray;

        //DigiDollar carried by this output, in cents.  Only added when non zero so ordinary
        //transactions keep the output shape they have always had.
        for (const auto& ddOutput: _ddOutputs) {
            if (ddOutput.first != output.vout) continue;
            outputObject["digidollar"] = static_cast<Json::UInt64>(ddOutput.second);
            //the DD... form DigiByte wallets show for this output(address stays the dgb1p form
            //DigiByte Core reports, which is what everything is indexed under)
            string ddAddress = DigiDollar::toDigiDollarAddress(output.address);
            if (!ddAddress.empty()) outputObject["ddAddress"] = ddAddress;
            break;
        }

        outputArray.append(outputObject);
    }
    result["vout"] = outputArray;

    // Add DigiDollar transaction data
    if (isDigiDollarTransaction()) {
        Json::Value digidollar(Json::objectValue);
        digidollar["type"] = isDigiDollarMint() ? "mint" : (isDigiDollarRedeem() ? "redeem" : "transfer");

        uint64_t total = 0;
        for (const auto& ddOutput: _ddOutputs) total += ddOutput.second;
        digidollar["cents"] = static_cast<Json::UInt64>(total);

        if (isDigiDollarMint()) {
            //vault details are only meaningful on a mint - this is the collateral being locked
            Json::Value vault(Json::objectValue);
            vault["vout"] = _ddVaultOutput;
            vault["collateral"] = static_cast<Json::UInt64>(_ddCollateral);
            vault["minted"] = static_cast<Json::UInt64>(_ddMinted);
            vault["lockHeight"] = _ddLockHeight;
            vault["lockTier"] = _ddLockTier;
            digidollar["vault"] = vault;
        }
        result["digidollar"] = digidollar;
    }

    // Add issuance
    if (isIssuance()) {
        DigiAsset issuedAsset = getIssuedAsset();
        result["issued"] = issuedAsset.toJSON();
    }

    // Add exchange data
    if (isExchangeTransaction()) {
        size_t count = getExchangeRateCount();
        Json::Value exchangeArray(Json::arrayValue);
        for (size_t i = 0; i < count; ++i) {
            Json::Value exchangeObj(Json::objectValue);
            ExchangeRate rateName = getExchangeRateName(i);
            exchangeObj["address"] = rateName.address;
            exchangeObj["index"] = rateName.index;
            exchangeObj["name"] = rateName.name;
            double rate = getExchangeRate(i);
            exchangeObj["rate"] = rate;
            exchangeArray.append(exchangeObj);
        }
        result["exchange"] = exchangeArray;
    }

    // Add KYC data
    if (isKYCTransaction()) {
        KYC kyc = getKYC();
        Json::Value kycObj(Json::objectValue);
        kycObj["address"] = kyc.getAddress();
        kycObj["country"] = kyc.getCountry();
        string name = kyc.getName();
        if (!name.empty()) {
            kycObj["name"] = name;
        }
        string hash = kyc.getHash();
        if (!hash.empty()) {
            kycObj["hash"] = hash;
        }
        kycObj["revoked"] = (!kyc.valid());
        result["kyc"] = kycObj;
    }

    return result;
}

/**
 * Returns the issued asset if there is one or throws an out_of_range exception
 */
DigiAsset DigiByteTransaction::getIssuedAsset() const {
    if (!isIssuance()) throw out_of_range("Not an issuance");
    return _newAsset;
}

unsigned int DigiByteTransaction::getHeight() const {
    return _height;
}


/**
 * Returns true if this transaction is still being built and can be modified.
 * Transactions loaded from chain are never writable.
 */
bool DigiByteTransaction::isWritable() const {
    return _txid.empty();
}

/**
 * Throws an exception if the transaction is not writable
 */
void DigiByteTransaction::checkWritable() const {
    if (!isWritable()) throw exception("Transaction is already on chain and can not be modified");
}

/**
 * Adds a UTXO that will be spent by this transaction.
 * Include the asset data(see Database::getAssetUTXO) so transfer instructions can be computed.
 * Fee only inputs do not need to be added here; they can be added by the wallet's fundrawtransaction.
 */
void DigiByteTransaction::addInput(const AssetUTXO& utxo) {
    checkWritable();
    if (_txType == DIGIASSET_ISSUANCE && !utxo.assets.empty()) {
        throw exception("Asset bearing inputs can not be used in an issuance(they would be burned)");
    }
    _inputs.push_back(utxo);
    if (!utxo.assets.empty()) {
        _assetFound = true;
        if (_txType == STANDARD) _txType = DIGIASSET_TRANSFER;
    }
}

/**
 * Marks this transaction as an issuance of the provided new asset(see DigiAsset new asset constructor).
 * The new assets can then be assigned to outputs with addDigiAssetOutput.
 */
void DigiByteTransaction::setIssuance(const DigiAsset& asset) {
    checkWritable();
    if (_assetFound) throw exception("Asset bearing inputs can not be used in an issuance(they would be burned)");
    _newAsset = asset;
    _txType = DIGIASSET_ISSUANCE;
}

/**
 * Marks amounts of assets on the inputs to be destroyed by this transaction.  The burn
 * travels as a transfer instruction targeting output 31, exactly what decodeAssetTransfer
 * treats as a burn.  Anything on the inputs that is neither burned nor assigned to an
 * asset output still needs an explicit change output.
 */
void DigiByteTransaction::addAssetBurn(const std::vector<DigiAsset>& assets) {
    checkWritable();
    if (!_assetFound) throw exception("Add the asset bearing inputs before declaring burns");
    if (_txType == DIGIASSET_ISSUANCE) throw exception("Issuances can not burn assets");
    for (const DigiAsset& asset: assets) {
        if (asset.getCount() == 0) throw exception("Can not burn 0 of an asset");
        _burns.push_back(asset);
    }
    _txType = DIGIASSET_BURN;
}

/**
 * Adds the outputs required by the issued asset's rules(signer/royalty/custom vote
 * address outputs - see DigiAssetRules::getRequiredOutputs).  Must be called AFTER all
 * asset outputs(the rules bitstream references these outputs by their final vout index)
 * and BEFORE any other extra outputs like storage pool fees.  No-op when the asset has
 * no rules or no outputs are needed.
 */
void DigiByteTransaction::addRuleOutputs() {
    checkWritable();
    if (_txType != DIGIASSET_ISSUANCE) throw exception("Rule outputs only apply to issuances");
    if (_ruleOutputsAdded) throw exception("Rule outputs already added");

    std::vector<DigiAssetRules::RuleOutput> required = _newAsset.getRules().getRequiredOutputs();
    _ruleOutputsStart = _outputs.size();
    _ruleOutputsAdded = true;
    for (const DigiAssetRules::RuleOutput& output: required) {
        addDigiByteOutput(output.address, output.sats);
    }
}

/**
 * Adds a DigiByte only output to the transaction being built.
 * Warning: fee and balance checks are not done here.  They are handled when the transaction
 * is funded by the wallet(fundrawtransaction will fail if the wallet lacks funds).
 */
void DigiByteTransaction::addDigiByteOutput(const string& address, uint64_t amount) {
    checkWritable();
    if (address.empty()) throw exception("Output address can not be blank");
    _outputs.emplace_back(AssetUTXO{
            .txid = "",
            .vout = static_cast<uint16_t>(_outputs.size()),
            .address = address,
            .digibyte = amount});
}

/**
 * Adds an asset bearing output to the transaction being built.
 * The output is given the standard asset dust value of DigiByte.
 * Asset outputs must be within the first 32 outputs(protocol limit on transfer instructions).
 */
void DigiByteTransaction::addDigiAssetOutput(const string& address, const vector<DigiAsset>& assets) {
    checkWritable();
    if (address.empty()) throw exception("Output address can not be blank");
    if (assets.empty()) throw exception("Asset output must contain at least 1 asset");
    if (_outputs.size() > 31) throw exception("Asset outputs must be within the first 32 outputs");
    for (const DigiAsset& asset: assets) {
        if (asset.getCount() == 0) throw exception("Asset output can not contain 0 of an asset");
    }
    _outputs.emplace_back(AssetUTXO{
            .txid = "",
            .vout = static_cast<uint16_t>(_outputs.size()),
            .address = address,
            .digibyte = DigiAssetConstants::DIGIBYTE_DUST,
            .assets = assets});
}

/**
 * Computes the transfer instruction section of an asset OP_RETURN from the difference between
 * input assets and desired output assets.  Mirrors the consumption logic of decodeAssetTransfer:
 * instructions consume asset chunks from asset bearing inputs strictly in order, front to back.
 * One instruction is emitted per (input chunk, output) pair so instructions never span inputs
 * (which keeps the encoding legal for all aggregation types including hybrid).
 *
 * Throws if input assets and output assets don't balance exactly.  Callers must explicitly
 * assign every input asset to an output(add a change output for any left over).
 */
void DigiByteTransaction::buildTransferInstructions(BitIO& data) const {
    //flatten input asset chunks in the same order decodeAssetTransfer consumes them
    vector<vector<DigiAsset>> inputs;
    if (_txType == DIGIASSET_ISSUANCE) {
        inputs.push_back(vector<DigiAsset>{_newAsset});
    } else {
        for (const AssetUTXO& vin: _inputs) {
            if (vin.assets.empty()) continue;
            inputs.push_back(vin.assets);
        }
    }
    if (inputs.empty()) throw exception("No assets to build transfer instructions for");

    //copy of desired output assets that we can count down as we assign
    vector<vector<DigiAsset>> desired;
    desired.reserve(_outputs.size());
    for (const AssetUTXO& vout: _outputs) desired.push_back(vout.assets);

    //copy of the burn amounts we can count down the same way
    vector<DigiAsset> burns = _burns;

    //walk input chunks in consumption order and route them to outputs
    for (vector<DigiAsset>& chunkList: inputs) {
        for (DigiAsset& chunk: chunkList) {
            uint64_t remaining = chunk.getCount();
            for (size_t o = 0; (o < desired.size()) && (remaining > 0); o++) {
                for (DigiAsset& want: desired[o]) {
                    if (want.getCount() == 0) continue;
                    if (want.getAssetIndex(true) != chunk.getAssetIndex(true)) continue;
                    uint64_t take = min(remaining, want.getCount());

                    //encode instruction: skip=0, range=0, percent=0, 5 bit output, fixed precision amount
                    if (o > 31) throw exception("Asset outputs must be within the first 32 outputs");
                    if ((o == 31) && (_txType == DIGIASSET_BURN)) throw exception("Output 31 is reserved for the burn marker in burn transactions");
                    data.appendBits(0, 3);
                    data.appendBits(o, 5);
                    BitIO amount = BitIO::makeFixedPrecision(take);
                    data.appendBits(amount);

                    want.setCount(want.getCount() - take);
                    remaining -= take;
                    if (remaining == 0) break;
                }
            }

            //anything declared for burning is routed to the burn marker(output 31)
            for (DigiAsset& burn: burns) {
                if (remaining == 0) break;
                if (burn.getCount() == 0) continue;
                if (burn.getAssetIndex(true) != chunk.getAssetIndex(true)) continue;
                uint64_t take = min(remaining, burn.getCount());
                data.appendBits(0, 3);
                data.appendBits(31, 5); //burn instruction
                BitIO amount = BitIO::makeFixedPrecision(take);
                data.appendBits(amount);
                burn.setCount(burn.getCount() - take);
                remaining -= take;
            }
            if (remaining > 0) throw exception("Input assets not fully assigned to outputs.  Add an asset change output");
        }
    }

    //make sure no output wants assets that weren't available on inputs
    for (const vector<DigiAsset>& vout: desired) {
        for (const DigiAsset& want: vout) {
            if (want.getCount() > 0) throw exception("Output requests more assets than inputs provide");
        }
    }
    for (const DigiAsset& burn: burns) {
        if (burn.getCount() > 0) throw exception("Burn requests more assets than inputs provide");
    }
}

/**
 * Encodes the OP_RETURN payload for the asset transaction being built.
 * Returns the payload as a hex string suitable for the "data" output of createrawtransaction
 * (the wallet adds the OP_RETURN opcode and push bytes itself).
 *
 * Supported types:
 *   DIGIASSET_ISSUANCE - opcode 0x01(metadata, no rules) or 0x05(no metadata).  Rule encoding not yet implemented.
 *   DIGIASSET_TRANSFER - opcode 0x15
 */
string DigiByteTransaction::encodeAssetOpReturn() const {
    BitIO data;
    data.appendBits(0x4441, 16); //"DA" magic
    data.appendBits(3, 8);       //version 3

    if (_txType == DIGIASSET_ISSUANCE) {
        DigiAssetRules rules = _newAsset.getRules();
        bool hasMetaData = !_newAsset.getCID().empty();

        //opcode: 1 = metadata no rules, 5 = no metadata no rules,
        //        3 = metadata + rewritable rules, 4 = metadata + locked rules
        if (rules.empty()) {
            data.appendBits(hasMetaData ? 0x01 : 0x05, 8);
        } else {
            if (!hasMetaData) throw exception("Assets with rules require metadata(rule op codes 3 and 4 always carry a metadata hash)");
            if (!_ruleOutputsAdded) throw exception("Call addRuleOutputs() before encoding an issuance with rules");
            data.appendBits(rules.isRewritable() ? 0x03 : 0x04, 8);
        }

        //32 byte sha256 of the metadata(derived from the raw mode cid)
        if (hasMetaData) {
            BitIO hash = BitIO::makeHexString(IPFS::cidToSha256(_newAsset.getCID()));
            data.appendBits(hash);
        }

        //number of assets to create
        BitIO count = BitIO::makeFixedPrecision(_newAsset.getCount());
        data.appendBits(count);

        //rules section(only op codes 3 and 4)
        if (!rules.empty()) rules.encode(data, _ruleOutputsStart);

        //transfer instructions assigning the new assets to outputs
        buildTransferInstructions(data);

        //issuance flags byte
        data.appendBits(_newAsset.getIssuanceFlags(), 8);
    } else if ((_txType == DIGIASSET_TRANSFER) || (_txType == DIGIASSET_BURN)) {
        data.appendBits((_txType == DIGIASSET_BURN) ? 0x25 : 0x15, 8);
        buildTransferInstructions(data);
    } else {
        throw exception("Transaction is not an asset transaction");
    }

    //convert to hex(everything encoded above is byte aligned)
    data.movePositionToBeginning();
    return data.getHexString(data.getLength() / 4);
}
