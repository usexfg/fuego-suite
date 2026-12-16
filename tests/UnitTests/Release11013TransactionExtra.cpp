// Vendored from the Fuego 1.10.13 release, tag 1.10.13, commit
// b8e8400af770118b9b8438ab96019f16147be51f. The tag defines and function bodies
// are copied verbatim; only the Release11013 namespace is added.
#include "Release11013TransactionExtra.h"

#include <cstring>

#include "Common/MemoryInputStream.h"
#include "Common/StreamTools.h"
#include "Common/StringOutputStream.h"
#include "Common/Varint.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "Serialization/BinaryInputStreamSerializer.h"
#include "Serialization/BinaryOutputStreamSerializer.h"
#include "Serialization/SerializationOverloads.h"

#undef TX_EXTRA_PADDING_MAX_COUNT
#undef TX_EXTRA_NONCE_MAX_COUNT
#undef TX_EXTRA_TAG_PADDING
#undef TX_EXTRA_TAG_PUBKEY
#undef TX_EXTRA_NONCE
#undef TX_EXTRA_MERGE_MINING_TAG
#undef TX_EXTRA_MESSAGE_TAG
#undef TX_EXTRA_TTL
#undef TX_EXTRA_HEAT_COMMITMENT
#undef TX_EXTRA_BURN_RECEIPT
#undef TX_EXTRA_DIGM_MINT
#undef TX_EXTRA_DIGM_ALBUM
#undef TX_EXTRA_DIGM_LISTEN_RIGHTS
#undef TX_EXTRA_DIGM_CURATOR
#undef TX_EXTRA_DIGM_CURATOR_COIN
#undef TX_EXTRA_SIMPLE_CD
#undef TX_EXTRA_COLD_COMMITMENT
#undef TX_EXTRA_COLD_RECEIPT
#undef TX_EXTRA_YIELD_COMMITMENT
#undef TX_EXTRA_ALIAS
#undef TX_EXTRA_ALIAS_RELEASE
#undef TX_EXTRA_ALIAS_TRANSFER
#undef TX_EXTRA_COLD_MIGRATION
#undef TX_EXTRA_LEGACY_BOND
#undef TX_EXTRA_LEGACY_BOND_CLAIM
#undef TX_EXTRA_DEPOSIT_SECRET
#undef TX_EXTRA_AMM_SWAP
#undef TX_EXTRA_AMM_ADD_LIQ
#undef TX_EXTRA_AMM_REM_LIQ
#undef TX_EXTRA_AMM_COMPOUND
#undef TX_EXTRA_AMM_CLAIM
#undef TX_EXTRA_HEAT_MINT_AUTH
#undef TX_EXTRA_AMM_SWAP_AUTH
#undef TX_EXTRA_AMM_LP_ADD_AUTH
#undef TX_EXTRA_AMM_LP_REM_AUTH
#undef TX_EXTRA_HEAT_SEND_AUTH
#undef TX_EXTRA_ORDER_PLACE
#undef TX_EXTRA_LIMIT_DEPOSIT
#undef TX_EXTRA_ORDER_CANCEL
#undef TX_EXTRA_MARKET_BUY_AUTH
#undef TX_EXTRA_MARKET_SELL_AUTH
#undef TX_EXTRA_LIMIT_WITHDRAW
#undef TX_EXTRA_NONCE_PAYMENT_ID
#define TX_EXTRA_PADDING_MAX_COUNT          255
#define TX_EXTRA_NONCE_MAX_COUNT            255
#define TX_EXTRA_TAG_PADDING                0x00
#define TX_EXTRA_TAG_PUBKEY                 0x01
#define TX_EXTRA_NONCE                      0x02
#define TX_EXTRA_MERGE_MINING_TAG           0x03
#define TX_EXTRA_MESSAGE_TAG                0x04
#define TX_EXTRA_TTL                        0x05
#define TX_EXTRA_HEAT_COMMITMENT            0x08
#define TX_EXTRA_BURN_RECEIPT               0x18
#define TX_EXTRA_DIGM_MINT                  0xA8
#define TX_EXTRA_DIGM_ALBUM                 0x0A
#define TX_EXTRA_DIGM_LISTEN_RIGHTS         0x0B
#define TX_EXTRA_DIGM_CURATOR               0x0C
#define TX_EXTRA_DIGM_CURATOR_COIN          0x1C
#define TX_EXTRA_SIMPLE_CD                0xCD
#define TX_EXTRA_COLD_COMMITMENT            0xCD
#define TX_EXTRA_COLD_RECEIPT               0x69
#define TX_EXTRA_YIELD_COMMITMENT           0x07
#define TX_EXTRA_ALIAS                      0xEA
#define TX_EXTRA_ALIAS_RELEASE              0xEC
#define TX_EXTRA_ALIAS_TRANSFER             0xED
#define TX_EXTRA_COLD_MIGRATION             0xCE
#define TX_EXTRA_LEGACY_BOND               0xCB
#define TX_EXTRA_LEGACY_BOND_CLAIM         0xCC
#define TX_EXTRA_DEPOSIT_SECRET             0xD5
#define TX_EXTRA_AMM_SWAP                   0xF0
#define TX_EXTRA_AMM_ADD_LIQ                0xF1
#define TX_EXTRA_AMM_REM_LIQ                0xF2
#define TX_EXTRA_AMM_COMPOUND               0xF3
#define TX_EXTRA_AMM_CLAIM                  0xF4
#define TX_EXTRA_HEAT_MINT_AUTH             0xF5
#define TX_EXTRA_AMM_SWAP_AUTH              0xF6
#define TX_EXTRA_AMM_LP_ADD_AUTH            0xF7
#define TX_EXTRA_AMM_LP_REM_AUTH            0xF8
#define TX_EXTRA_HEAT_SEND_AUTH             0xF9
#define TX_EXTRA_ORDER_PLACE                0xFA
#define TX_EXTRA_LIMIT_DEPOSIT              0xFB
#define TX_EXTRA_ORDER_CANCEL               0x0F
#define TX_EXTRA_MARKET_BUY_AUTH            0xFC
#define TX_EXTRA_MARKET_SELL_AUTH           0xFD
#define TX_EXTRA_LIMIT_WITHDRAW             0xFE
#define TX_EXTRA_NONCE_PAYMENT_ID           0x00

namespace Release11013
{
  using namespace Common;
  using namespace CryptoNote;
  using Release11013::TransactionExtraMergeMiningTag;

void doSerialize(TransactionExtraMergeMiningTag& tag, ISerializer& serializer) {
  uint64_t depth = static_cast<uint64_t>(tag.depth);
  serializer(depth, "depth");
  tag.depth = static_cast<size_t>(depth);
  serializer(tag.merkleRoot, "merkle_root");
}

void serialize(TransactionExtraMergeMiningTag& tag, ISerializer& serializer) {
  if (serializer.type() == ISerializer::OUTPUT) {
    std::string field;
    StringOutputStream os(field);
    BinaryOutputStreamSerializer output(os);
    doSerialize(tag, output);
    serializer(field, "");
  } else {
    std::string field;
    serializer(field, "");
    MemoryInputStream stream(field.data(), field.size());
    BinaryInputStreamSerializer input(stream);
    doSerialize(tag, input);
  }
}

  bool getBurnReceiptFromExtra(const std::vector<uint8_t>& tx_extra, TransactionExtraBurnReceipt& burnReceipt);
  bool getAliasReleaseFromExtra(const std::vector<uint8_t>& tx_extra, TransactionExtraAliasRelease& release);
  bool getAliasTransferFromExtra(const std::vector<uint8_t>& tx_extra, TransactionExtraAliasTransfer& transfer);

  bool parseTransactionExtra(const std::vector<uint8_t> &transactionExtra, std::vector<TransactionExtraField> &transactionExtraFields)
  {
    transactionExtraFields.clear();

    if (transactionExtra.empty())
      return true;

    try
    {
      MemoryInputStream iss(transactionExtra.data(), transactionExtra.size());
      BinaryInputStreamSerializer ar(iss);

      int c = 0;

      while (!iss.endOfStream())
      {
        c = read<uint8_t>(iss);
        switch (c)
        {
        case TX_EXTRA_TAG_PADDING:
        {
          size_t size = 1;
          for (; !iss.endOfStream() && size <= TX_EXTRA_PADDING_MAX_COUNT; ++size)
          {
            if (read<uint8_t>(iss) != 0)
            {
              return false;
            }
          }

          if (size > TX_EXTRA_PADDING_MAX_COUNT)
          {
            return false;
          }

          transactionExtraFields.push_back(TransactionExtraPadding{size});
          break;
        }

        case TX_EXTRA_TAG_PUBKEY:
        {
          TransactionExtraPublicKey extraPk;
          ar(extraPk.publicKey, "public_key");
          transactionExtraFields.push_back(extraPk);
          break;
        }

        case TX_EXTRA_NONCE:
        {
          TransactionExtraNonce extraNonce;
          uint8_t size = read<uint8_t>(iss);
          if (size > 0)
          {
            extraNonce.nonce.resize(size);
            read(iss, extraNonce.nonce.data(), extraNonce.nonce.size());
          }

          transactionExtraFields.push_back(extraNonce);
          break;
        }

        case TX_EXTRA_MERGE_MINING_TAG:
        {
          TransactionExtraMergeMiningTag mmTag;
          ar(mmTag, "mm_tag");
          transactionExtraFields.push_back(mmTag);
          break;
        }

        case TX_EXTRA_MESSAGE_TAG:
        {
          tx_extra_message message;
          ar(message.data, "message");
          transactionExtraFields.push_back(message);
          break;
        }

        case TX_EXTRA_TTL:
        {
          uint8_t size;
          readVarint(iss, size);
          TransactionExtraTTL ttl;
          readVarint(iss, ttl.ttl);
          transactionExtraFields.push_back(ttl);
          break;
        }

        case TX_EXTRA_HEAT_COMMITMENT:
        {
          TransactionExtraHeatCommitment heatCommitment;
          read(iss, heatCommitment.commitment.data, sizeof(heatCommitment.commitment.data));
          heatCommitment.amount = 0;
          for (int i = 0; i < 8; ++i) {
            heatCommitment.amount |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
          }
          uint8_t heatMetaSize = read<uint8_t>(iss);
          if (heatMetaSize > 0) {
            heatCommitment.metadata.resize(heatMetaSize);
            read(iss, heatCommitment.metadata.data(), heatMetaSize);
          }
          transactionExtraFields.push_back(heatCommitment);
          break;
        }
        case TX_EXTRA_COLD_MIGRATION:
        {
          TransactionExtraColdMigration migration;
          read(iss, migration.originalTxHash.data, sizeof(migration.originalTxHash.data));
          read(iss, migration.commitment.data, sizeof(migration.commitment.data));
          migration.amount = 0;
          for (int i = 0; i < 8; ++i) {
            migration.amount |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
          }
          migration.term = 0;
          for (int i = 0; i < 4; ++i) {
            migration.term |= static_cast<uint32_t>(read<uint8_t>(iss)) << (i * 8);
          }
          migration.targetChainId = read<uint8_t>(iss);
          transactionExtraFields.push_back(migration);
          break;
        }

        case TX_EXTRA_LEGACY_BOND:
        {
          TransactionExtraLegacyBond bond;
          read(iss, bond.originalTxHash.data, sizeof(bond.originalTxHash.data));
          bond.amount = 0;
          for (int i = 0; i < 8; ++i) {
            bond.amount |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
          }
          bond.originalCreationHeight = 0;
          for (int i = 0; i < 4; ++i) {
            bond.originalCreationHeight |= static_cast<uint32_t>(read<uint8_t>(iss)) << (i * 8);
          }
          transactionExtraFields.push_back(bond);
          break;
        }

        case TX_EXTRA_LEGACY_BOND_CLAIM:
        {
          TransactionExtraLegacyBondClaim claim;
          claim.claimedInterest = 0;
          for (int i = 0; i < 8; ++i) {
            claim.claimedInterest |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
          }
          transactionExtraFields.push_back(claim);
          break;
        }

        case TX_EXTRA_BURN_RECEIPT:
        {
          TransactionExtraBurnReceipt burnReceipt;
          if (getBurnReceiptFromExtra(transactionExtra, burnReceipt)) {
            transactionExtraFields.push_back(burnReceipt);
          } else {
            return false;
          }
          break;
        }

         case TX_EXTRA_DEPOSIT_SECRET:
         {
           uint8_t dsLen = read<uint8_t>(iss);
           if (dsLen > 0) {
             for (uint8_t i = 0; i < dsLen; ++i)
               read<uint8_t>(iss);
           }
           break;
         }

         case TX_EXTRA_AMM_SWAP:
         {
           TransactionExtraAmmSwap swap;
           swap.direction = read<uint8_t>(iss);
           swap.inputAmount = 0;
           for (int i = 0; i < 8; ++i)
             swap.inputAmount |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
           swap.minOutput = 0;
           for (int i = 0; i < 8; ++i)
             swap.minOutput |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
           transactionExtraFields.push_back(swap);
           break;
         }

         case TX_EXTRA_AMM_ADD_LIQ:
         {
           TransactionExtraAmmAddLiquidity add;
           add.amountXfg = 0;
           for (int i = 0; i < 8; ++i)
             add.amountXfg |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
           add.amountHeat = 0;
           for (int i = 0; i < 8; ++i)
             add.amountHeat |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
           transactionExtraFields.push_back(add);
           break;
         }

          case TX_EXTRA_AMM_REM_LIQ:
          {
            TransactionExtraAmmRemoveLiquidity rem;
            rem.lpSharesBurned = 0;
            for (int i = 0; i < 8; ++i)
              rem.lpSharesBurned |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
            rem.minAmountXfg = 0;
            for (int i = 0; i < 8; ++i)
              rem.minAmountXfg |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
            rem.minAmountHeat = 0;
            for (int i = 0; i < 8; ++i)
              rem.minAmountHeat |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
            transactionExtraFields.push_back(rem);
            break;
          }

          case TX_EXTRA_AMM_COMPOUND:
          {
            TransactionExtraAmmCompound compound;
            transactionExtraFields.push_back(compound);
            break;
          }

          case TX_EXTRA_AMM_CLAIM:
          {
            TransactionExtraAmmClaim claim;
            claim.lpShares = 0;
            for (int i = 0; i < 8; ++i)
              claim.lpShares |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
            claim.minAmountXfg = 0;
            for (int i = 0; i < 8; ++i)
              claim.minAmountXfg |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
            claim.minAmountHeat = 0;
            for (int i = 0; i < 8; ++i)
              claim.minAmountHeat |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
            transactionExtraFields.push_back(claim);
             break;
           }

           case TX_EXTRA_HEAT_MINT_AUTH:
           {
             TransactionExtraHeatMintAuth auth;
             auth.xfgBurned = 0;
             for (int i = 0; i < 8; ++i)
               auth.xfgBurned |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
             auth.heatMinted = 0;
             for (int i = 0; i < 8; ++i)
               auth.heatMinted |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
             transactionExtraFields.push_back(auth);
              break;
            }

            case TX_EXTRA_HEAT_SEND_AUTH:
            {
              TransactionExtraHeatSendAuth auth;
              auth.heatAmount = 0;
              for (int i = 0; i < 8; ++i)
                auth.heatAmount |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
              transactionExtraFields.push_back(auth);
              break;
            }

            case TX_EXTRA_AMM_SWAP_AUTH:
           {
             TransactionExtraAmmSwapAuth auth;
             auth.direction = read<uint8_t>(iss);
             auth.inputAmount = 0;
             for (int i = 0; i < 8; ++i)
               auth.inputAmount |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
             auth.outputAmount = 0;
             for (int i = 0; i < 8; ++i)
               auth.outputAmount |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
             auth.minOutput = 0;
             for (int i = 0; i < 8; ++i)
               auth.minOutput |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
             transactionExtraFields.push_back(auth);
             break;
           }

           case TX_EXTRA_AMM_LP_ADD_AUTH:
           {
             TransactionExtraLpAddAuth auth;
             auth.amountXfg = 0;
             for (int i = 0; i < 8; ++i)
               auth.amountXfg |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
             auth.amountHeat = 0;
             for (int i = 0; i < 8; ++i)
               auth.amountHeat |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
             auth.lpShares = 0;
             for (int i = 0; i < 8; ++i)
               auth.lpShares |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
             transactionExtraFields.push_back(auth);
             break;
           }

            case TX_EXTRA_AMM_LP_REM_AUTH:
            {
              TransactionExtraLpRemoveAuth auth;
              auth.lpSharesBurned = 0;
              for (int i = 0; i < 8; ++i)
                auth.lpSharesBurned |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
              auth.minAmountXfg = 0;
              for (int i = 0; i < 8; ++i)
                auth.minAmountXfg |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
              auth.minAmountHeat = 0;
              for (int i = 0; i < 8; ++i)
                auth.minAmountHeat |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
              transactionExtraFields.push_back(auth);
              break;
            }

            case TX_EXTRA_ORDER_PLACE:
            {
              TransactionExtraOrderPlace order;
              order.side = read<uint8_t>(iss);
              order.price = 0;
              for (int i = 0; i < 8; ++i)
                order.price |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
              order.expiration = 0;
              for (int i = 0; i < 4; ++i)
                order.expiration |= static_cast<uint32_t>(read<uint8_t>(iss)) << (i * 8);
              transactionExtraFields.push_back(order);
              break;
            }

            case TX_EXTRA_ORDER_CANCEL:
            {
              TransactionExtraOrderCancel cancel;
              read(iss, cancel.orderId.data, sizeof(cancel.orderId.data));
              transactionExtraFields.push_back(cancel);
              break;
            }

            case TX_EXTRA_MARKET_BUY_AUTH:
            {
              TransactionExtraMarketBuyAuth auth;
              auth.xfgWanted = 0;
              for (int i = 0; i < 8; ++i)
                auth.xfgWanted |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
              auth.maxHeatCost = 0;
              for (int i = 0; i < 8; ++i)
                auth.maxHeatCost |= static_cast<uint64_t>(read<uint8_t>(iss)) << (i * 8);
              transactionExtraFields.push_back(auth);
              break;
            }

            case TX_EXTRA_MARKET_SELL_AUTH:
            {
              TransactionExtraMarketSellAuth auth;
              readVarint(iss, auth.xfgToSell);
              readVarint(iss, auth.minHeatReceive);
              transactionExtraFields.push_back(auth);
              break;
            }

            case TX_EXTRA_LIMIT_DEPOSIT:
            {
              TransactionExtraLimitDeposit deposit;
              deposit.side = read<uint8_t>(iss);
              readVarint(iss, deposit.amount);
              readVarint(iss, deposit.targetPrice);
              readVarint(iss, deposit.expiration);
              read(iss, deposit.orderId.data, sizeof(deposit.orderId.data));
              read(iss, deposit.addressHash.data, sizeof(deposit.addressHash.data));
              transactionExtraFields.push_back(deposit);
              break;
            }

            case TX_EXTRA_LIMIT_WITHDRAW:
            {
              TransactionExtraLimitWithdraw withdraw;
              read(iss, withdraw.orderId.data, sizeof(withdraw.orderId.data));
              transactionExtraFields.push_back(withdraw);
              break;
            }

            case TX_EXTRA_ALIAS_RELEASE:
           {
             TransactionExtraAliasRelease release;
             if (getAliasReleaseFromExtra(transactionExtra, release)) {
               transactionExtraFields.push_back(release);
             } else {
               return false;
             }
             break;
           }

           case TX_EXTRA_ALIAS_TRANSFER:
           {
             TransactionExtraAliasTransfer transfer;
             if (getAliasTransferFromExtra(transactionExtra, transfer)) {
               transactionExtraFields.push_back(transfer);
             } else {
               return false;
             }
             break;
           }

           default:
             return false;
       }
     }
     }
     catch (std::exception &)
    {
      return false;
    }

    return true;
  }

  bool TransactionExtraAliasRelease::serialize(ISerializer &s)
  {
    s(version, "version");
    s(alias, "alias");
    s(aliasHash, "aliasHash");
    s(ownerAddress, "ownerAddress");
    s(proof, "proof");
    return true;
  }

  bool TransactionExtraAliasTransfer::serialize(ISerializer &s)
  {
    s(version, "version");
    s(alias, "alias");
    s(aliasHash, "aliasHash");
    s(oldOwnerAddress, "oldOwnerAddress");
    s(newOwnerAddress, "newOwnerAddress");
    s(newAddressHash, "newAddressHash");
    s(proof, "proof");
    return true;
  }

  bool getMergeMiningTagFromExtra(const std::vector<uint8_t> &tx_extra, TransactionExtraMergeMiningTag &mm_tag)
  {
    std::vector<TransactionExtraField> tx_extra_fields;
    parseTransactionExtra(tx_extra, tx_extra_fields);

    return findTransactionExtraFieldByType(tx_extra_fields, mm_tag);
  }

  bool getBurnReceiptFromExtra(const std::vector<uint8_t>& tx_extra, TransactionExtraBurnReceipt& burnReceipt) {
    if (tx_extra.empty() || tx_extra[0] != TX_EXTRA_BURN_RECEIPT) {
      return false;
    }

    size_t pos = 1;

    // Parse proof_pubkey (32 bytes)
    if (pos + sizeof(Crypto::PublicKey) > tx_extra.size()) return false;
    std::memcpy(&burnReceipt.proof_pubkey, &tx_extra[pos], sizeof(Crypto::PublicKey));
    pos += sizeof(Crypto::PublicKey);

    // Parse tx_hash (variable length)
    if (pos >= tx_extra.size()) return false;
    uint32_t hashLen = 0;
    for (int i = 0; i < 4 && pos < tx_extra.size(); ++i, ++pos) {
      hashLen |= static_cast<uint32_t>(tx_extra[pos]) << (i * 8);
    }
    if (pos + hashLen > tx_extra.size()) return false;
    burnReceipt.tx_hash.assign(reinterpret_cast<const char*>(&tx_extra[pos]), hashLen);
    pos += hashLen;

    // Parse timestamp (8 bytes)
    if (pos + 8 > tx_extra.size()) return false;
    burnReceipt.timestamp = 0;
    for (int i = 0; i < 8; ++i) {
      burnReceipt.timestamp |= static_cast<uint64_t>(tx_extra[pos + i]) << (i * 8);
    }

    return true;
  }

  bool getAliasReleaseFromExtra(const std::vector<uint8_t>& tx_extra, TransactionExtraAliasRelease& release) {
    for (size_t i = 0; i < tx_extra.size(); ++i) {
      if (tx_extra[i] == TX_EXTRA_ALIAS_RELEASE) {
        size_t offset = i + 1;
        if (offset >= tx_extra.size()) return false;
        uint64_t size = 0;
        auto begin = tx_extra.begin() + offset;
        auto end = tx_extra.end();
        int bytes_read = Tools::read_varint<64, std::vector<uint8_t>::const_iterator, uint64_t>(std::move(begin), std::move(end), size);
        if (bytes_read <= 0) return false;
        offset += bytes_read;
        if (offset + size > tx_extra.size()) return false;
        BinaryArray ba(tx_extra.begin() + offset, tx_extra.begin() + offset + size);
        return fromBinaryArray(release, ba);
      }
    }
    return false;
  }

  bool getAliasTransferFromExtra(const std::vector<uint8_t>& tx_extra, TransactionExtraAliasTransfer& transfer) {
    for (size_t i = 0; i < tx_extra.size(); ++i) {
      if (tx_extra[i] == TX_EXTRA_ALIAS_TRANSFER) {
        size_t offset = i + 1;
        if (offset >= tx_extra.size()) return false;
        uint64_t size = 0;
        auto begin = tx_extra.begin() + offset;
        auto end = tx_extra.end();
        int bytes_read = Tools::read_varint<64, std::vector<uint8_t>::const_iterator, uint64_t>(std::move(begin), std::move(end), size);
        if (bytes_read <= 0) return false;
        offset += bytes_read;
        if (offset + size > tx_extra.size()) return false;
        BinaryArray ba(tx_extra.begin() + offset, tx_extra.begin() + offset + size);
        return fromBinaryArray(transfer, ba);
      }
    }
    return false;
  }
}
